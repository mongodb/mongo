// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/oplog_applier_impl.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/util/bson_extract.h"
#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/change_stream_pre_images_collection_manager.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/index/index_constants.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/change_stream_pre_and_post_images_options_gen.h"
#include "mongo/db/pipeline/change_stream_preimage_gen.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/idempotency_test_fixture.h"
#include "mongo/db/repl/image_collection_entry_gen.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/new_primary_noop.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_applier.h"
#include "mongo/db/repl/oplog_applier_batcher_test_fixture.h"
#include "mongo/db/repl/oplog_applier_impl_test_fixture.h"
#include "mongo/db/repl/oplog_applier_utils.h"
#include "mongo/db/repl/oplog_buffer.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_or_grouped_inserts.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/repl/replication_consistency_markers_impl.h"
#include "mongo/db/repl/replication_consistency_markers_mock.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/replication_process.h"
#include "mongo/db/repl/replication_recovery_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/rss/attached_storage/attached_persistence_provider.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/internal_session_pool.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_control.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/database_holder.h"
#include "mongo/db/shard_role/shard_catalog/document_validation.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/stats/counters.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/transaction/session_table.h"
#include "mongo/db/transaction/session_table_manager.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/db/update/document_diff_serialization.h"
#include "mongo/db/update/update_oplog_entry_serialization.h"
#include "mongo/executor/network_interface_mock.h"
#include "mongo/executor/task_executor.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/platform/atomic.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"
#include "mongo/util/version/releases.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/optional.hpp>
#include <fmt/format.h>

namespace mongo {
namespace repl {
namespace {
using namespace std::literals::string_view_literals;

CollectionAcquisition acquireCollForRead(OperationContext* opCtx, const NamespaceString& nss) {
    return acquireCollection(
        opCtx,
        CollectionAcquisitionRequest(nss,
                                     PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kRead),
        MODE_IS);
}

template <typename T, bool enable>
class SetSteadyStateConstraints : public T {
protected:
    void setUp() override {
        T::setUp();
        _constraintsEnabled = oplogApplicationEnforcesSteadyStateConstraints.load();
        oplogApplicationEnforcesSteadyStateConstraints.store(enable);
    }

    void tearDown() override {
        oplogApplicationEnforcesSteadyStateConstraints.store(_constraintsEnabled);
        T::tearDown();
    }

private:
    bool _constraintsEnabled;
};

typedef SetSteadyStateConstraints<OplogApplierImplTest, false>
    OplogApplierImplTestDisableSteadyStateConstraints;
typedef SetSteadyStateConstraints<OplogApplierImplTest, true>
    OplogApplierImplTestEnableSteadyStateConstraints;

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsInsertDocumentDatabaseMissing) {
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, {});
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentDatabaseMissing) {

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test.t");
    NamespaceString otherNss = NamespaceString::createNamespaceString_forTest("test.othername");
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, {});
    int prevDeleteFromMissing = replOpCounters().deletesFromMissingNamespace->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    auto postDeleteFromMissing = replOpCounters().deletesFromMissingNamespace->value();
    ASSERT_EQ(1, postDeleteFromMissing - prevDeleteFromMissing);

    ASSERT_EQ(postDeleteFromMissing,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("deleteFromMissingNamespace")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentDatabaseMissing) {
    NamespaceString otherNss = NamespaceString::createNamespaceString_forTest("test.othername");
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, {});
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);
}

TEST_F(OplogApplierImplTest,
       applyOplogEntryOrGroupedInsertsInsertDocumentCollectionLookupByUUIDFails) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createDatabase(_opCtx.get(), nss.db_forTest());
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kInsert, otherNss, kUuid);
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentCollectionLookupByUUIDFails) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createDatabase(_opCtx.get(), nss.db_forTest());
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, kUuid);
    int prevDeleteFromMissing = replOpCounters().deletesFromMissingNamespace->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    auto postDeleteFromMissing = replOpCounters().deletesFromMissingNamespace->value();
    ASSERT_EQ(1, postDeleteFromMissing - prevDeleteFromMissing);

    ASSERT_EQ(postDeleteFromMissing,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("deleteFromMissingNamespace")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentCollectionLookupByUUIDFails) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createDatabase(_opCtx.get(), nss.db_forTest());
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, kUuid);
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsInsertDocumentCollectionMissing) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createDatabase(_opCtx.get(), nss.db_forTest());
    // Even though the collection doesn't exist, this is handled in the actual application function,
    // which in the case of this test just ignores such errors. This tests mostly that we don't
    // implicitly create the collection.
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, {});
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);
    ASSERT_FALSE(collectionExists(_opCtx.get(), nss));
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentCollectionMissing) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createDatabase(_opCtx.get(), nss.db_forTest());
    // Even though the collection doesn't exist, this is handled in the actual application function,
    // which in the case of this test just ignores such errors. This tests mostly that we don't
    // implicitly create the collection.
    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, {});
    int prevDeleteFromMissing = replOpCounters().deletesFromMissingNamespace->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    ASSERT_FALSE(collectionExists(_opCtx.get(), nss));
    auto postDeleteFromMissing = replOpCounters().deletesFromMissingNamespace->value();
    ASSERT_EQ(1, postDeleteFromMissing - prevDeleteFromMissing);

    ASSERT_EQ(postDeleteFromMissing,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("deleteFromMissingNamespace")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentCollectionMissing) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createDatabase(_opCtx.get(), nss.db_forTest());
    // With steady state constraints enabled, attempting to delete from a missing collection is an
    // error.
    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, {});
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsInsertDocumentCollectionExists) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    repl::createCollection(_opCtx.get(), nss, {});
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, {});
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentDocMissing) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    repl::createCollection(_opCtx.get(), nss, {});
    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, {});
    int prevDeleteWasEmpty = replOpCounters().deletesWasEmpty->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    auto postDeleteWasEmpty = replOpCounters().deletesWasEmpty->value();
    ASSERT_EQ(1, postDeleteWasEmpty - prevDeleteWasEmpty);

    ASSERT_EQ(postDeleteWasEmpty,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("deleteWasEmpty")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteDocumentDocMissing) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    repl::createCollection(_opCtx.get(), nss, {});
    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, {});
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NoSuchKey>);
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsDeleteDocumentCollectionAndDocExist) {
    // Setup the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(_opCtx.get())
        .createPreImagesCollection(_opCtx.get());
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createCollection(
        _opCtx.get(), nss, createRecordChangeStreamPreAndPostImagesCollectionOptions());
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {BSON("_id" << 0)}, 0));
    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, {});
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsInsertExistingDocument) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCollectionWithUuid(_opCtx.get(), nss);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {BSON("_id" << 0)}, 0));
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, uuid);
    int prevInsertOnExistingDoc = replOpCounters().insertsOnExistingDoc->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    auto postInsertOnExistingDoc = replOpCounters().insertsOnExistingDoc->value();
    ASSERT_EQ(1, postInsertOnExistingDoc - prevInsertOnExistingDoc);

    ASSERT_EQ(postInsertOnExistingDoc,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("insertOnExistingDoc")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsInsertExistingDocument) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCollectionWithUuid(_opCtx.get(), nss);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {BSON("_id" << 0)}, 0));
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, uuid);
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::DuplicateKey, op, nss, false);
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsUpdateMissingDocument) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeOplogEntry(repl::OpTypeEnum::kUpdate,
                             nss,
                             uuid,
                             update_oplog_entry::makeDeltaOplogEntry(
                                 BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                             BSON("_id" << 0));
    int prevUpdateOnMissingDoc = replOpCounters().updatesOnMissingDoc->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
    auto postUpdateOnMissingDoc = replOpCounters().updatesOnMissingDoc->value();
    ASSERT_EQ(1, postUpdateOnMissingDoc - prevUpdateOnMissingDoc);

    ASSERT_EQ(postUpdateOnMissingDoc,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("updateOnMissingDoc")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsUpdateMissingDocument) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeOplogEntry(repl::OpTypeEnum::kUpdate,
                             nss,
                             uuid,
                             update_oplog_entry::makeDeltaOplogEntry(
                                 BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                             BSON("_id" << 0));
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(
        ErrorCodes::UpdateOperationFailed, op, nss, false);
}

UUID createCappedCollectionWithUuid(OperationContext* opCtx, const NamespaceString& nss) {
    CollectionOptions options;
    options.uuid = UUID::gen();
    options.capped = true;
    options.cappedSize = 1024 * 1024;
    createCollection(opCtx, nss, options);
    return options.uuid.value();
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsInsertExistingDocumentCappedCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCappedCollectionWithUuid(_opCtx.get(), nss);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {BSON("_id" << 0)}, 0));
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, uuid);
    // Without steady state constraints the insert is retried as an upsert, so the divergence is
    // tolerated.
    unittest::LogCaptureGuard logs;
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    ASSERT_EQ(1, countToleratedCappedViolationLogs(logs, kInsertOnExistingDocMsg));
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsInsertExistingDocumentCappedCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCappedCollectionWithUuid(_opCtx.get(), nss);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {BSON("_id" << 0)}, 0));
    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, uuid);
    // With steady state constraints the DuplicateKey error stops replication, so it must not be
    // reported as harmless capped divergence.
    unittest::LogCaptureGuard logs;
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::DuplicateKey, op, nss, false);
    ASSERT_EQ(0, countToleratedCappedViolationLogs(logs, kInsertOnExistingDocMsg));
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsUpdateMissingDocumentCappedCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCappedCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeOplogEntry(repl::OpTypeEnum::kUpdate,
                             nss,
                             uuid,
                             update_oplog_entry::makeDeltaOplogEntry(
                                 BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                             BSON("_id" << 0));
    unittest::LogCaptureGuard logs;
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
    ASSERT_EQ(1, countToleratedCappedViolationLogs(logs, kUpdateOnMissingDocMsg));
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsUpdateMissingDocumentCappedCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCappedCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeOplogEntry(repl::OpTypeEnum::kUpdate,
                             nss,
                             uuid,
                             update_oplog_entry::makeDeltaOplogEntry(
                                 BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                             BSON("_id" << 0));
    // Updates that match nothing on capped collections are tolerated even when enforcing steady
    // state constraints.
    unittest::LogCaptureGuard logs;
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    ASSERT_EQ(1, countToleratedCappedViolationLogs(logs, kUpdateWasEmptyMsg));
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteMissingDocumentCappedCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCappedCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, uuid);
    // Deletes that delete nothing on capped collections are tolerated even when enforcing steady
    // state constraints.
    unittest::LogCaptureGuard logs;
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    ASSERT_EQ(1, countToleratedCappedViolationLogs(logs, kDeleteWasEmptyMsg));
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsInsertDocumentCollectionLockedByUUID) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto uuid = createCollectionWithUuid(_opCtx.get(), nss);
    // Test that the collection to lock is determined by the UUID and not the 'ns' field.
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kInsert, otherNss, uuid);
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
}

TEST_F(OplogApplierImplTestDisableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteMissingDocCollectionLockedByUUID) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    options.uuid = kUuid;
    createCollection(_opCtx.get(), nss, options);

    // Test that the collection to lock is determined by the UUID and not the 'ns' field.
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, options.uuid);
    int prevDeleteWasEmpty = replOpCounters().deletesWasEmpty->value();
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, false);
    auto postDeleteWasEmpty = replOpCounters().deletesWasEmpty->value();
    ASSERT_EQ(1, postDeleteWasEmpty - prevDeleteWasEmpty);

    ASSERT_EQ(postDeleteWasEmpty,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("deleteWasEmpty")
                  .Long());
}

TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsDeleteMissingDocCollectionLockedByUUID) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    options.uuid = kUuid;
    createCollection(_opCtx.get(), nss, options);

    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, options.uuid);
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NoSuchKey>);
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsDeleteDocumentCollectionLockedByUUID) {
    // Setup the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(_opCtx.get())
        .createPreImagesCollection(_opCtx.get());
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options = createRecordChangeStreamPreAndPostImagesCollectionOptions();
    options.uuid = kUuid;
    createCollection(_opCtx.get(), nss, options);

    // Make sure the document to be deleted exists.
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {BSON("_id" << 0)}, 0));

    // Test that the collection to lock is determined by the UUID and not the 'ns' field.
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest(nss.getSisterNS("othername"));
    auto op = makeOplogEntry(OpTypeEnum::kDelete, otherNss, options.uuid);
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
}

TEST_F(OplogApplierImplTest, applyOplogEntryToRecordChangeStreamPreImages) {
    // Setup the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(_opCtx.get())
        .createPreImagesCollection(_opCtx.get());

    // Create the collection.
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    options.uuid = kUuid;
    options.changeStreamPreAndPostImagesOptions.setEnabled(true);
    createCollection(_opCtx.get(), nss, options);

    struct TestCase {
        repl::OpTypeEnum opType;
        OplogApplication::Mode applicationMode;
        boost::optional<bool> fromMigrate;
        bool shouldRecordPreImage;
    };

    // Generate test cases.
    std::vector<TestCase> testCases;
    auto generateTestCasesForOperations = [&](OplogApplication::Mode applicationMode,
                                              boost::optional<bool> fromMigrate,
                                              bool shouldRecordPreImage) {
        for (auto&& opType : {repl::OpTypeEnum::kUpdate, repl::OpTypeEnum::kDelete}) {
            testCases.push_back({opType, applicationMode, fromMigrate, shouldRecordPreImage});
        }
    };
    generateTestCasesForOperations(OplogApplication::Mode::kSecondary, {}, true);
    generateTestCasesForOperations(OplogApplication::Mode::kUnstableRecovering, {}, true);
    generateTestCasesForOperations(OplogApplication::Mode::kStableRecovering, {}, true);
    generateTestCasesForOperations(OplogApplication::Mode::kInitialSync, {}, false);
    const auto kFromMigrate{true};
    generateTestCasesForOperations(OplogApplication::Mode::kSecondary, kFromMigrate, false);
    generateTestCasesForOperations(
        OplogApplication::Mode::kUnstableRecovering, kFromMigrate, false);
    generateTestCasesForOperations(OplogApplication::Mode::kStableRecovering, kFromMigrate, false);
    generateTestCasesForOperations(OplogApplication::Mode::kInitialSync, kFromMigrate, false);

    int docId{0};
    for (auto&& testCase : testCases) {
        auto document = BSON("_id" << docId);
        auto&& documentId = document;

        // Make sure the document to be modified exists.
        ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {document}, 0));

        // Make an oplog entry.
        auto op = makeOplogEntry(
            [opCtx = _opCtx.get()] {
                WriteUnitOfWork wuow{opCtx};
                ScopeGuard guard{[&wuow] {
                    wuow.commit();
                }};
                return repl::getNextOpTime(opCtx);
            }(),
            testCase.opType,
            nss,
            options.uuid,
            testCase.opType == repl::OpTypeEnum::kUpdate
                ? update_oplog_entry::makeDeltaOplogEntry(
                      BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}")))
                : documentId,
            {documentId},
            testCase.fromMigrate);

        // Apply the oplog entry.
        ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
            _opCtx.get(), ApplierOperation{&op}, testCase.applicationMode));

        // Load pre-image and cleanup the state.
        WriteUnitOfWork wuow{_opCtx.get()};
        ChangeStreamPreImageId preImageId{*(options.uuid), op.getOpTime().getTimestamp(), 0};
        BSONObj preImageDocumentKey = BSON("_id" << preImageId.toBSON());
        auto preImageLoadResult =
            getStorageInterface()->deleteById(_opCtx.get(),
                                              NamespaceString::kChangeStreamPreImagesNamespace,
                                              preImageDocumentKey.firstElement());
        repl::getNextOpTime(_opCtx.get());
        wuow.commit();

        std::string testDesc{str::stream()
                             << "TestCase: opType: " << idl::serialize(testCase.opType) << " mode: "
                             << OplogApplication::modeToString(testCase.applicationMode)
                             << " fromMigrate: " << (testCase.fromMigrate.get_value_or(false))
                             << " shouldRecordPreImage: " << testCase.shouldRecordPreImage};

        // Check if pre-image was recorded.
        if (testCase.shouldRecordPreImage) {
            ASSERT_OK(preImageLoadResult) << testDesc;

            // Verify that the pre-image document is correct.
            const auto preImageDocument = ChangeStreamPreImage::parse(preImageLoadResult.getValue(),
                                                                      IDLParserContext{"test"});
            ASSERT_BSONOBJ_EQ(preImageDocument.getPreImage(), document);
            ASSERT_EQUALS(preImageDocument.getOperationTime(), op.getWallClockTime()) << testDesc;

        } else {
            ASSERT_FALSE(preImageLoadResult.isOK()) << testDesc;
        }
        ++docId;
    }
}

// Applying an oplog entry for a tenant-scoped collection carries a nonempty 'tid'. This exercises
// the secondary / recovery pre-image path (writeChangeStreamPreImage in oplog.cpp).
TEST_F(OplogApplierImplTest, ApplyOplogEntryToRecordChangeStreamPreImagesForTenantCollection) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    // Setup the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(_opCtx.get())
        .createPreImagesCollection(_opCtx.get());

    // Create a tenant-scoped collection with pre-images enabled.
    const TenantId tenantId{OID::gen()};
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(tenantId, "test", "t");
    CollectionOptions options;
    options.uuid = kUuid;
    options.changeStreamPreAndPostImagesOptions.setEnabled(true);
    createCollection(_opCtx.get(), nss, options);

    // The secondary and both recovery modes record change stream pre-images.
    const std::vector<OplogApplication::Mode> modes{OplogApplication::Mode::kSecondary,
                                                    OplogApplication::Mode::kUnstableRecovering,
                                                    OplogApplication::Mode::kStableRecovering};

    int docId{0};
    for (const auto mode : modes) {
        const auto document = BSON("_id" << docId);
        ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {document}, 0));

        // Make a delete oplog entry for the tenant-scoped collection.
        auto op = makeOplogEntry(
            [opCtx = _opCtx.get()] {
                WriteUnitOfWork wuow{opCtx};
                ScopeGuard guard{[&wuow] {
                    wuow.commit();
                }};
                return repl::getNextOpTime(opCtx);
            }(),
            repl::OpTypeEnum::kDelete,
            nss,
            options.uuid,
            document,
            {document},
            boost::none);

        // The oplog entry must carry a nonempty tid, otherwise this test would not exercise the
        // removed invariant.
        ASSERT_TRUE(op.getTid().has_value()) << OplogApplication::modeToString(mode);
        ASSERT_EQ(*op.getTid(), tenantId) << OplogApplication::modeToString(mode);

        // Apply the oplog entry in the given application mode.
        ASSERT_OK(
            _applyOplogEntryOrGroupedInsertsWrapper(_opCtx.get(), ApplierOperation{&op}, mode))
            << OplogApplication::modeToString(mode);

        // Exactly one pre-image must be recorded in the shared pre-images collection.
        ChangeStreamPreImageId preImageId{*options.uuid, op.getOpTime().getTimestamp(), 0};
        BSONObj preImageDocumentKey = BSON("_id" << preImageId.toBSON());
        auto preImageLoadResult =
            getStorageInterface()->findById(_opCtx.get(),
                                            NamespaceString::kChangeStreamPreImagesNamespace,
                                            preImageDocumentKey.firstElement());
        ASSERT_OK(preImageLoadResult) << OplogApplication::modeToString(mode);
        const auto preImage =
            ChangeStreamPreImage::parse(preImageLoadResult.getValue(), IDLParserContext{"test"});
        ASSERT_BSONOBJ_EQ(preImage.getPreImage(), document) << OplogApplication::modeToString(mode);

        ++docId;
    }
}

// Test that applying extracted sub-ops from an applyOps with mixed fromMigrate values
// correctly records pre-images only for non-fromMigrate operations. This mirrors the real
// secondary oplog application path: extract sub-ops from applyOps, then apply individually.
TEST_F(OplogApplierImplTest, ApplyApplyOpsWithMixedFromMigrateRecordsCorrectPreImages) {
    // Setup the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(_opCtx.get())
        .createPreImagesCollection(_opCtx.get());

    // Create the collection with pre-images enabled.
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    options.uuid = kUuid;
    options.changeStreamPreAndPostImagesOptions.setEnabled(true);
    createCollection(_opCtx.get(), nss, options);

    // Insert two documents to be updated.
    auto doc0 = BSON("_id" << 0 << "x" << 0);
    auto doc1 = BSON("_id" << 1 << "x" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc0}, 0));
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc1}, 0));

    // Get an optime for the applyOps entry.
    auto opTime = [opCtx = _opCtx.get()] {
        WriteUnitOfWork wuow{opCtx};
        ScopeGuard guard{[&wuow] {
            wuow.commit();
        }};
        return repl::getNextOpTime(opCtx);
    }();

    auto deltaUpdate = update_oplog_entry::makeDeltaOplogEntry(
        BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}")));

    // Build two update sub-ops: one NOT fromMigrate, one fromMigrate.
    BSONObj subOp0 = BSON("op" << "u"
                               << "ns" << nss.ns_forTest() << "ui" << *options.uuid << "o"
                               << deltaUpdate << "o2" << BSON("_id" << 0));
    BSONObj subOp1 = BSON("op" << "u"
                               << "ns" << nss.ns_forTest() << "ui" << *options.uuid << "o"
                               << deltaUpdate << "o2" << BSON("_id" << 1) << "fromMigrate" << true);

    // Construct the applyOps command oplog entry (no top-level fromMigrate since mixed).
    auto applyOpsCmd = BSON("applyOps" << BSON_ARRAY(subOp0 << subOp1));
    auto entry = makeCommandOplogEntry(opTime, nss, applyOpsCmd);

    // Extract sub-ops from the applyOps entry, mimicking the real secondary oplog application
    // path (OplogApplierImpl extracts ops then applies them individually).
    std::vector<OplogEntry> extractedOps;
    ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &extractedOps);
    ASSERT_EQ(extractedOps.size(), 2);

    // Verify fromMigrate propagation from extraction.
    ASSERT_FALSE(extractedOps[0].getFromMigrate().value_or(false))
        << "First extracted op should NOT have fromMigrate";
    ASSERT_TRUE(extractedOps[1].getFromMigrate().value_or(false))
        << "Second extracted op should have fromMigrate=true";

    // Apply each extracted op individually on the secondary.
    for (auto& extractedOp : extractedOps) {
        ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
            _opCtx.get(), ApplierOperation{&extractedOp}, OplogApplication::Mode::kSecondary));
    }

    // Check pre-image for the non-fromMigrate update (doc0, applyOpsIndex=0): should exist.
    {
        ChangeStreamPreImageId preImageId0{*options.uuid, opTime.getTimestamp(), 0};
        BSONObj preImageDocumentKey0 = BSON("_id" << preImageId0.toBSON());
        auto preImageLoadResult0 =
            getStorageInterface()->findById(_opCtx.get(),
                                            NamespaceString::kChangeStreamPreImagesNamespace,
                                            preImageDocumentKey0.firstElement());
        ASSERT_OK(preImageLoadResult0) << "Pre-image should be recorded for non-fromMigrate op";
        auto preImage0 =
            ChangeStreamPreImage::parse(preImageLoadResult0.getValue(), IDLParserContext{"test"});
        ASSERT_BSONOBJ_EQ(preImage0.getPreImage(), doc0);
    }

    // Check pre-image for the fromMigrate update (doc1, applyOpsIndex=1): should NOT exist.
    {
        ChangeStreamPreImageId preImageId1{*options.uuid, opTime.getTimestamp(), 1};
        BSONObj preImageDocumentKey1 = BSON("_id" << preImageId1.toBSON());
        auto preImageLoadResult1 =
            getStorageInterface()->findById(_opCtx.get(),
                                            NamespaceString::kChangeStreamPreImagesNamespace,
                                            preImageDocumentKey1.firstElement());
        ASSERT_NOT_OK(preImageLoadResult1) << "Pre-image should NOT be recorded for fromMigrate op";
    }
}

TEST_F(OplogApplierImplTest, CreateCollectionCommand) {
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto op = BSON("op" << "c"
                        << "ns" << nss.getCommandNS().ns_forTest() << "wall" << Date_t() << "o"
                        << BSON("create" << nss.coll()) << "ts" << Timestamp(1, 1) << "ui"
                        << UUID::gen());
    bool applyCmdCalled = false;
    _opObserver->onCreateCollectionFn = [&](OperationContext* opCtx,
                                            const NamespaceString& collNss,
                                            const CollectionOptions&,
                                            const BSONObj&,
                                            const boost::optional<CreateCollCatalogIdentifier>&,
                                            bool recordIdsReplicated) {
        applyCmdCalled = true;
        ASSERT_TRUE(opCtx);
        ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isDbLockedForMode(nss.dbName(), MODE_IX));
        ASSERT_EQUALS(nss, collNss);
    };
    auto entry = OplogEntry(op);
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kInitialSync));
    ASSERT_TRUE(applyCmdCalled);
    ASSERT_TRUE(collectionExists(_opCtx.get(), nss));
}

TEST_F(OplogApplierImplTest, CreateCollectionCommandMultitenant) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);

    auto tid{TenantId(OID::gen())};
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.foo");

    auto op = BSON("create" << nss.coll());
    bool applyCmdCalled = false;
    _opObserver->onCreateCollectionFn = [&](OperationContext* opCtx,
                                            const NamespaceString& collNss,
                                            const CollectionOptions&,
                                            const BSONObj&,
                                            const boost::optional<CreateCollCatalogIdentifier>&,
                                            bool recordIdsReplicated) {
        applyCmdCalled = true;
        ASSERT_TRUE(opCtx);
        ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isDbLockedForMode(nss.dbName(), MODE_IX));
        ASSERT_TRUE(collNss.tenantId());
        ASSERT_EQ(tid, collNss.tenantId().get());
        ASSERT_EQUALS(nss, collNss);
    };

    const auto entry = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nss);
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));
    ASSERT_TRUE(applyCmdCalled);
}

TEST_F(OplogApplierImplTest, CreateCollectionCommandMultitenantRequireTenantIDFalse) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", false);

    auto tid{TenantId(OID::gen())};
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.foo");

    auto op = BSON("op" << "c"
                        << "ns" << nss.getCommandNS().toStringWithTenantId_forTest() << "wall"
                        << Date_t() << "o" << BSON("create" << nss.coll()) << "ts"
                        << Timestamp(1, 1) << "ui" << UUID::gen());


    bool applyCmdCalled = false;
    _opObserver->onCreateCollectionFn = [&](OperationContext* opCtx,
                                            const NamespaceString& collNss,
                                            const CollectionOptions&,
                                            const BSONObj&,
                                            const boost::optional<CreateCollCatalogIdentifier>&,
                                            bool recordIdsReplicated) {
        applyCmdCalled = true;
        ASSERT_TRUE(opCtx);
        ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isDbLockedForMode(nss.dbName(), MODE_IX));
        ASSERT_TRUE(collNss.tenantId());
        ASSERT_EQ(tid, collNss.tenantId().get());
        ASSERT_EQUALS(nss, collNss);
    };

    auto entry = OplogEntry(op);
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));
    ASSERT_TRUE(applyCmdCalled);
}

TEST_F(OplogApplierImplTest, CreateCollectionCommandMultitenantAlreadyExists) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);

    auto tid1{TenantId(OID::gen())};
    auto tid2{TenantId(OID::gen())};
    std::string commonNamespace("test.foo");
    NamespaceString nssTenant1 =
        NamespaceString::createNamespaceString_forTest(tid1, commonNamespace);
    NamespaceString nssTenant2 =
        NamespaceString::createNamespaceString_forTest(tid2, commonNamespace);
    ASSERT_NE(tid1, tid2);

    CollectionOptions options;
    options.uuid = kUuid;

    repl::createCollection(_opCtx.get(), nssTenant1, options);

    bool applyCmdCalled = false;

    // Target this callback to only work with nssTenant2
    _opObserver->onCreateCollectionFn = [&](OperationContext* opCtx,
                                            const NamespaceString& collNss,
                                            const CollectionOptions&,
                                            const BSONObj&,
                                            const boost::optional<CreateCollCatalogIdentifier>&,
                                            bool recordIdsReplicated) {
        applyCmdCalled = true;
        ASSERT_TRUE(opCtx);
        ASSERT_TRUE(
            shard_role_details::getLocker(opCtx)->isDbLockedForMode(nssTenant2.dbName(), MODE_IX));
        ASSERT_TRUE(collNss.tenantId());
        ASSERT_EQ(tid2, collNss.tenantId().get());
        ASSERT_EQUALS(nssTenant2, collNss);
    };

    ASSERT_TRUE(collectionExists(_opCtx.get(), nssTenant1));
    ASSERT_FALSE(collectionExists(_opCtx.get(), nssTenant2));

    const auto entry1 =
        makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nssTenant1, options);
    const auto entry2 =
        makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nssTenant2, UUID::gen());

    // This fails silently so we won't see any indication of a collision, but we can also assert
    // that the opObserver event above won't be called in the event of a collision.
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry1}, OplogApplication::Mode::kSecondary));
    ASSERT_FALSE(applyCmdCalled);

    ASSERT_TRUE(collectionExists(_opCtx.get(), nssTenant1));
    ASSERT_FALSE(collectionExists(_opCtx.get(), nssTenant2));

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry2}, OplogApplication::Mode::kSecondary));
    ASSERT_TRUE(applyCmdCalled);

    ASSERT_TRUE(collectionExists(_opCtx.get(), nssTenant1));
    ASSERT_TRUE(collectionExists(_opCtx.get(), nssTenant2));
}

TEST_F(OplogApplierImplTest, RenameCollectionCommandMultitenant) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);

    auto tid{TenantId(OID::gen())};  // rename should not occur across tenants
    const NamespaceString sourceNss =
        NamespaceString::createNamespaceString_forTest(tid, "test.foo");
    const NamespaceString targetNss =
        NamespaceString::createNamespaceString_forTest(tid, "test.bar");

    auto oRename = BSON("renameCollection" << sourceNss.toString_forTest() << "to"
                                           << targetNss.toString_forTest() << "tid" << tid);

    repl::createCollection(_opCtx.get(), sourceNss, {});
    // createCollection uses an actual opTime, so we must generate an actually opTime in the future.
    auto opTime = [opCtx = _opCtx.get()] {
        WriteUnitOfWork wuow{opCtx};
        ScopeGuard guard{[&wuow] {
            wuow.commit();
        }};
        return repl::getNextOpTime(opCtx);
    }();
    auto op = makeCommandOplogEntry(opTime, sourceNss, oRename, {});

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary));
    ASSERT_FALSE(collectionExists(_opCtx.get(), sourceNss));
    ASSERT_TRUE(collectionExists(_opCtx.get(), targetNss));
}

TEST_F(OplogApplierImplTest, RenameCollectionCommandMultitenantRequireTenantIDFalse) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", false);

    auto tid{TenantId(OID::gen())};  // rename should not occur across tenants
    const NamespaceString sourceNss =
        NamespaceString::createNamespaceString_forTest(tid, "test.foo");
    const NamespaceString targetNss =
        NamespaceString::createNamespaceString_forTest(tid, "test.bar");

    auto oRename = BSON("renameCollection" << sourceNss.toStringWithTenantId_forTest() << "to"
                                           << targetNss.toStringWithTenantId_forTest());

    repl::createCollection(_opCtx.get(), sourceNss, {});
    // createCollection uses an actual opTime, so we must generate an actually opTime in the future.
    auto opTime = [opCtx = _opCtx.get()] {
        WriteUnitOfWork wuow{opCtx};
        ScopeGuard guard{[&wuow] {
            wuow.commit();
        }};
        return repl::getNextOpTime(opCtx);
    }();
    auto op = makeCommandOplogEntry(opTime, sourceNss, oRename, {});

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary));
    ASSERT_FALSE(collectionExists(_opCtx.get(), sourceNss));
    ASSERT_TRUE(collectionExists(_opCtx.get(), targetNss));
}

TEST_F(OplogApplierImplTest, RenameCollectionCommandMultitenantAcrossTenantsRequireTenantIDFalse) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", false);

    auto tid{TenantId(OID::gen())};
    auto wrongTid{TenantId(OID::gen())};  // rename should not occur across tenants
    const NamespaceString sourceNss =
        NamespaceString::createNamespaceString_forTest(tid, "test.foo");
    const NamespaceString targetNss =
        NamespaceString::createNamespaceString_forTest(tid, "test.bar");
    const NamespaceString wrongTargetNss =
        NamespaceString::createNamespaceString_forTest(wrongTid, targetNss.toString_forTest());

    ASSERT_NE(sourceNss, wrongTargetNss);

    auto oRename = BSON("renameCollection" << sourceNss.toStringWithTenantId_forTest() << "to"
                                           << wrongTargetNss.toStringWithTenantId_forTest());

    repl::createCollection(_opCtx.get(), sourceNss, {});
    // createCollection uses an actual opTime, so we must generate an actually opTime in the future.
    auto opTime = [opCtx = _opCtx.get()] {
        WriteUnitOfWork wuow{opCtx};
        ScopeGuard guard{[&wuow] {
            wuow.commit();
        }};
        return repl::getNextOpTime(opCtx);
    }();
    auto op = makeCommandOplogEntry(opTime, sourceNss, oRename, {});

    ASSERT_EQ(ErrorCodes::IllegalOperation,
              _applyOplogEntryOrGroupedInsertsWrapper(
                  _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary));
    ASSERT_TRUE(collectionExists(_opCtx.get(), sourceNss));
    ASSERT_FALSE(collectionExists(_opCtx.get(), targetNss));
    ASSERT_FALSE(collectionExists(_opCtx.get(), wrongTargetNss));
}

OplogEntry makeInvalidateOp(OpTime opTime,
                            const NamespaceString& nss,
                            BSONObj document,
                            OperationSessionInfo sessionInfo,
                            mongo::UUID uuid) {
    return DurableOplogEntry(opTime,                     // optime
                             OpTypeEnum::kUpdate,        // opType
                             nss,                        // namespace
                             uuid,                       // uuid
                             boost::none,                // fromMigrate
                             boost::none,                // checkExistenceForDiffInsert
                             boost::none,                // versionContext
                             OplogEntry::kOplogVersion,  // version
                             document,                   // o
                             boost::none,                // o2
                             sessionInfo,                // sessionInfo
                             boost::none,                // upsert
                             Date_t(),                   // wall clock time
                             {},                         // statement ids
                             boost::none,  // optime of previous write within same transaction
                             boost::none,  // pre-image optime
                             boost::none,  // post-image optime
                             boost::none,  // ShardId of resharding recipient
                             boost::none,  // _id
                             RetryImageEnum::kPreImage);  // needsRetryImage
}

TEST_F(OplogApplierImplTest, applyOplogEntryToInvalidateChangeStreamPreImages) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    createCollection(_opCtx.get(), NamespaceString::kConfigImagesNamespace, options);

    auto document = BSON("_id" << 0);

    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);

    const BSONObj preImage(BSON("_id" << 2 << "post" << 1));
    OpTime opTime = OpTime();

    repl::ImageEntry imageEntry;
    imageEntry.set_id(sessionId);
    imageEntry.setTxnNumber(2);
    imageEntry.setTs(opTime.getTimestamp());
    imageEntry.setImageKind(repl::RetryImageEnum::kPreImage);
    imageEntry.setImage(preImage);
    imageEntry.setInvalidated(false);

    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {imageEntry.toBSON()}, 0));

    {
        auto sideCollection = acquireCollection(
            _opCtx.get(),
            CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(_opCtx.get()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto imageEntry =
            ImageEntry::parse(Helpers::findOneForTesting(
                                  _opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
                              IDLParserContext("test"));
        ASSERT_FALSE(imageEntry.getInvalidated());
    }

    // Make an oplog entry to invalidate the pre image.
    OplogEntry invalidateOp = makeInvalidateOp(OpTime(), nss, document, sessionInfo, kUuid);

    // Apply the oplog entry.
    {
        repl::UnreplicatedWritesBlock uwb(_opCtx.get());
        DisableDocumentValidationForInternalOp validationDisabler(_opCtx.get());
        ASSERT_THROWS(applyOplogEntryOrGroupedInserts(_opCtx.get(),
                                                      ApplierOperation{&invalidateOp},
                                                      OplogApplication::Mode::kInitialSync,
                                                      /* isDataConsistent */ false),
                      ExceptionFor<ErrorCodes::NamespaceNotFound>);
    }

    auto sideCollection = acquireCollection(
        _opCtx.get(),
        CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                     PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                     repl::ReadConcernArgs::get(_opCtx.get()),
                                     AcquisitionPrerequisites::kRead),
        MODE_IS);
    imageEntry = ImageEntry::parse(
        Helpers::findOneForTesting(_opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
        IDLParserContext("test"));
    ASSERT(imageEntry.getInvalidated());
}

TEST_F(OplogApplierImplTest, applyOplogEntryToInvalidateNonModPreImages) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    createCollection(_opCtx.get(), NamespaceString::kConfigImagesNamespace, options);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);

    auto document = BSON("_id" << 0);

    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);

    const BSONObj preImage(BSON("_id" << 2 << "post" << 1));
    OpTime opTime = OpTime();

    repl::ImageEntry imageEntry;
    imageEntry.set_id(sessionId);
    imageEntry.setTxnNumber(2);
    imageEntry.setTs(opTime.getTimestamp());
    imageEntry.setImageKind(repl::RetryImageEnum::kPreImage);
    imageEntry.setImage(preImage);
    imageEntry.setInvalidated(false);

    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {imageEntry.toBSON()}, 0));

    {
        auto sideCollection = acquireCollection(
            _opCtx.get(),
            CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(_opCtx.get()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto imageEntry =
            ImageEntry::parse(Helpers::findOneForTesting(
                                  _opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
                              IDLParserContext("test"));
        ASSERT_FALSE(imageEntry.getInvalidated());
    }
    OpTime updateOpTime{{2, 1}, 1};
    auto updateOp = makeOplogEntry(updateOpTime,
                                   repl::OpTypeEnum::kUpdate,
                                   nss,
                                   collUUID,
                                   update_oplog_entry::makeDeltaOplogEntry(BSON(
                                       doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                                   BSON("_id" << 0),  // o2
                                   boost::none,       // fromMigrate
                                   sessionInfo,
                                   RetryImageEnum::kPreImage);

    // Apply the oplog entry.
    {
        repl::UnreplicatedWritesBlock uwb(_opCtx.get());
        DisableDocumentValidationForInternalOp validationDisabler(_opCtx.get());
        ASSERT_NOT_OK(applyOplogEntryOrGroupedInserts(_opCtx.get(),
                                                      ApplierOperation{&updateOp},
                                                      OplogApplication::Mode::kInitialSync,
                                                      /* isDataConsistent */ false));
    }

    auto sideCollection = acquireCollection(
        _opCtx.get(),
        CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                     PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                     repl::ReadConcernArgs::get(_opCtx.get()),
                                     AcquisitionPrerequisites::kRead),
        MODE_IS);
    imageEntry = ImageEntry::parse(
        Helpers::findOneForTesting(_opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
        IDLParserContext("test"));

    ASSERT(imageEntry.getInvalidated());
}


// Tests we correctly handle the case in SERVER-79033 where we attempt to invalidate the image
// collection entry for a given lsid but we have already written an invalidate entry with a later
// timestamp.
TEST_F(OplogApplierImplTest, ImageCollectionInvalidationInInitialSyncHandlesConflictingUpsert) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    CollectionOptions options;
    createCollection(_opCtx.get(), NamespaceString::kConfigImagesNamespace, options);

    auto document = BSON("_id" << 0);

    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);

    const BSONObj preImage(BSON("_id" << 2));
    OpTime opTime = OpTime();

    repl::ImageEntry imageEntry;
    imageEntry.set_id(sessionId);
    imageEntry.setTxnNumber(2);
    imageEntry.setTs(opTime.getTimestamp());
    imageEntry.setImageKind(repl::RetryImageEnum::kPreImage);
    imageEntry.setImage(preImage);
    imageEntry.setInvalidated(false);

    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {imageEntry.toBSON()}, 0));

    {
        auto sideCollection = acquireCollection(
            _opCtx.get(),
            CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(_opCtx.get()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto imageEntry =
            ImageEntry::parse(Helpers::findOneForTesting(
                                  _opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
                              IDLParserContext("test"));
        ASSERT_FALSE(imageEntry.getInvalidated());
    }

    OpTime invalidateOpTime = OpTime(Timestamp(1686186824, 50), 1);
    OpTime earlierInvalidateOpTime = OpTime(Timestamp(1686186824, 47), 1);

    // Make an oplog entry to invalidate the pre image.
    OplogEntry invalidateOp = makeInvalidateOp(invalidateOpTime, nss, document, sessionInfo, kUuid);

    // Apply the first oplog entry which should lead us to write an invalidate entry.
    {
        repl::UnreplicatedWritesBlock uwb(_opCtx.get());
        DisableDocumentValidationForInternalOp validationDisabler(_opCtx.get());
        ASSERT_THROWS(applyOplogEntryOrGroupedInserts(_opCtx.get(),
                                                      ApplierOperation{&invalidateOp},
                                                      OplogApplication::Mode::kInitialSync,
                                                      /* isDataConsistent */ false),
                      ExceptionFor<ErrorCodes::NamespaceNotFound>);

        // Confirm that we wrote an invalidate entry.
        auto sideCollection = acquireCollection(
            _opCtx.get(),
            CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(_opCtx.get()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        imageEntry =
            ImageEntry::parse(Helpers::findOneForTesting(
                                  _opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
                              IDLParserContext("test"));
        ASSERT(imageEntry.getInvalidated());
        ASSERT_EQ(imageEntry.getTs(), invalidateOpTime.getTimestamp());
    }

    // Create and attempt to apply another entry that will also lead us to try to insert an
    // invalidate document, but with an earlier timestamp than the first one. If we don't switch to
    // upsert:false on retry, then we will hang indefinitely here due to repeated write conflicts,
    // as we will never observe the existing document due to its timestamp being later than ours.
    OplogEntry earlierInvalidateOp =
        makeInvalidateOp(earlierInvalidateOpTime, nss, document, sessionInfo, kUuid);

    {
        repl::UnreplicatedWritesBlock uwb(_opCtx.get());
        DisableDocumentValidationForInternalOp validationDisabler(_opCtx.get());
        ASSERT_THROWS(applyOplogEntryOrGroupedInserts(_opCtx.get(),
                                                      ApplierOperation{&earlierInvalidateOp},
                                                      OplogApplication::Mode::kInitialSync,
                                                      /* isDataConsistent */ false),
                      ExceptionFor<ErrorCodes::NamespaceNotFound>);
    }

    // The image collection entgry should be unchanged.
    auto sideCollection = acquireCollection(
        _opCtx.get(),
        CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                     PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                     repl::ReadConcernArgs::get(_opCtx.get()),
                                     AcquisitionPrerequisites::kRead),
        MODE_IS);
    imageEntry = ImageEntry::parse(
        Helpers::findOneForTesting(_opCtx.get(), sideCollection, BSON("_id" << sessionId.toBSON())),
        IDLParserContext("test"));
    ASSERT(imageEntry.getInvalidated());
}

TEST_F(IdempotencyTest, CollModCommandMultitenant) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);

    auto tid{TenantId(OID::gen())};
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.foo");

    setNss(nss);  // IdempotencyTest keeps nss state, update with tid

    bool applyCmdCalled = false;
    _opObserver->onCollModFn = [&](OperationContext* opCtx,
                                   const NamespaceString& targetNss,
                                   const UUID& uuid,
                                   const BSONObj& collModCmd,
                                   const CollectionOptions& oldCollOptions,
                                   boost::optional<IndexCollModInfo> indexInfo) {
        applyCmdCalled = true;

        ASSERT_TRUE(targetNss.tenantId());
        ASSERT_EQ(targetNss, nss);
    };

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_SECONDARY));
    ASSERT_OK(
        runOpInitialSync(makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nss, kUuid)));
    ASSERT_OK(runOpInitialSync(
        buildIndex(BSON("createdAt" << 1), BSON("expireAfterSeconds" << 3600), kUuid)));

    auto indexChange = fromjson("{keyPattern: {createdAt:1}, expireAfterSeconds:4000}");
    auto collModCmd = BSON("collMod" << nss.coll() << "index" << indexChange);
    auto op = makeCommandOplogEntry(nextOpTime(), nss, collModCmd, /*object2=*/boost::none, kUuid);

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary));
    ASSERT_TRUE(applyCmdCalled);
}

TEST_F(IdempotencyTest, CollModCommandMultitenantWrongTenant) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);

    auto tid1{TenantId(OID::gen())};
    auto tid2{TenantId(OID::gen())};
    std::string commonNamespace("test.foo");
    NamespaceString nssTenant1 =
        NamespaceString::createNamespaceString_forTest(tid1, commonNamespace);
    NamespaceString nssTenant2 =
        NamespaceString::createNamespaceString_forTest(tid2, commonNamespace);
    ASSERT_NE(tid1, tid2);

    setNss(nssTenant1);  // IdempotencyTest keeps nss state, update with tid of the created nss

    bool applyCmdCalled = false;
    _opObserver->onCollModFn = [&](OperationContext* opCtx,
                                   const NamespaceString& targetNss,
                                   const UUID& uuid,
                                   const BSONObj& collModCmd,
                                   const CollectionOptions& oldCollOptions,
                                   boost::optional<IndexCollModInfo> indexInfo) {
        applyCmdCalled = true;  // We should not be able to reach this
    };

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_SECONDARY));
    ASSERT_OK(runOpInitialSync(
        makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), nssTenant1, kUuid)));
    ASSERT_OK(runOpInitialSync(
        buildIndex(BSON("createdAt" << 1), BSON("expireAfterSeconds" << 3600), kUuid)));

    auto indexChange = fromjson("{keyPattern: {createdAt:1}, expireAfterSeconds:4000}");
    auto collModCmd = BSON("collMod" << nssTenant2.coll() << "index" << indexChange);
    auto op =
        makeCommandOplogEntry(nextOpTime(), nssTenant2, collModCmd, /*object2=*/boost::none, kUuid);

    // A NamespaceNotFound error is absorbed by the applier, but we can still determine the
    // op_observer callback was never called
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary));
    ASSERT_FALSE(applyCmdCalled);
}

/**
 * Test only subclass of OplogApplierImpl that does not apply oplog entries, but tracks ops.
 */
class TrackOpsAppliedApplier : public OplogApplierImpl {
public:
    using OplogApplierImpl::OplogApplierImpl;

    Status applyOplogBatchPerWorker(OperationContext* opCtx,
                                    std::vector<ApplierOperation>& ops,
                                    WorkerMultikeyPathInfo& workerMultikeyPathInfo,
                                    bool isDataConsistent) override;

    std::vector<OplogEntry> getOperationsApplied() {
        std::lock_guard lk(_mutex);
        return _operationsApplied;
    }

private:
    std::vector<OplogEntry> _operationsApplied;
    // Synchronize reads and writes to 'operationsApplied'.
    std::mutex _mutex;
};

Status TrackOpsAppliedApplier::applyOplogBatchPerWorker(
    OperationContext* opCtx,
    std::vector<ApplierOperation>& ops,
    WorkerMultikeyPathInfo& workerMultikeyPathInfo,
    const bool isDataConsistent) {
    std::lock_guard lk(_mutex);
    for (auto&& opPtr : ops) {
        _operationsApplied.push_back(*opPtr);
    }
    return Status::OK();
}

using OplogApplierImplTestDeathTest = OplogApplierImplTest;
DEATH_TEST_F(OplogApplierImplTestDeathTest,
             MultiApplyAbortsWhenNoOperationsAreGiven,
             "!ops.empty()") {
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    TrackOpsAppliedApplier oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    oplogApplier.applyOplogBatch(_opCtx.get(), {}).getStatus().ignore();
}

DEATH_TEST_F(OplogApplierImplTestDeathTest, SteadyStateRidOnNonRridCollectionGrouped, "11454703") {
    auto nss = NamespaceString::createNamespaceString_forTest(
        "test.SteadyStateRidOnNonRridCollectionGrouped");
    createCollection(_opCtx.get(), nss, {});

    auto op1 = makeInsertDocumentOplogEntry({Timestamp(Seconds(1), 1), 1LL}, nss, BSON("_id" << 1));

    MutableOplogEntry op2Mutable;
    op2Mutable.setOpType(OpTypeEnum::kInsert);
    op2Mutable.setNss(nss);
    op2Mutable.setObject(BSON("_id" << 2));
    op2Mutable.setObject2(BSON("_id" << 2));
    op2Mutable.setOpTime({Timestamp(Seconds(1), 2), 1LL});
    op2Mutable.setRecordId(RecordId(2));
    op2Mutable.setWallClockTime(Date_t::now());
    auto op2 = OplogEntry(op2Mutable.toBSON());

    std::vector<ApplierOperation> ops = {ApplierOperation{&op1}, ApplierOperation{&op2}};
    OplogEntryOrGroupedInserts groupedInserts(ops.begin(), ops.end());

    (void)_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), groupedInserts, OplogApplication::Mode::kSecondary);
}

DEATH_TEST_F(OplogApplierImplTestDeathTest, SteadyStateNoRidOnRridCollectionGrouped, "11454703") {
    auto nss = NamespaceString::createNamespaceString_forTest(
        "test.SteadyStateNoRidOnRridCollectionGrouped");
    unittest::ServerParameterGuard featureFlagController =
        unittest::ServerParameterGuard("featureFlagRecordIdsReplicated", true);
    createCollection(_opCtx.get(), nss, {});

    MutableOplogEntry op1Mutable;
    op1Mutable.setOpType(OpTypeEnum::kInsert);
    op1Mutable.setNss(nss);
    op1Mutable.setObject(BSON("_id" << 1));
    op1Mutable.setObject2(BSON("_id" << 1));
    op1Mutable.setOpTime({Timestamp(Seconds(1), 1), 1LL});
    op1Mutable.setRecordId(RecordId(1));
    op1Mutable.setWallClockTime(Date_t::now());
    auto op1 = OplogEntry(op1Mutable.toBSON());

    auto op2 = makeInsertDocumentOplogEntry({Timestamp(Seconds(1), 2), 1LL}, nss, BSON("_id" << 2));

    std::vector<ApplierOperation> ops = {ApplierOperation{&op1}, ApplierOperation{&op2}};
    OplogEntryOrGroupedInserts groupedInserts(ops.begin(), ops.end());

    (void)_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), groupedInserts, OplogApplication::Mode::kSecondary);
}

bool _testOplogEntryIsForCappedCollection(OperationContext* opCtx,
                                          ReplicationCoordinator* const replCoord,
                                          ReplicationConsistencyMarkers* const consistencyMarkers,
                                          StorageInterface* const storageInterface,
                                          const NamespaceString& nss,
                                          const CollectionOptions& options) {
    auto workerPool = makeReplWorkerPool();
    createCollection(opCtx, nss, options);

    auto op = makeInsertDocumentOplogEntry({Timestamp(Seconds(1), 0), 1LL}, nss, BSON("a" << 1));
    ASSERT_FALSE(op.isForCappedCollection());

    NoopOplogApplierObserver observer;
    TrackOpsAppliedApplier oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        replCoord,
        consistencyMarkers,
        storageInterface,
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    auto lastOpTime = unittest::assertGet(oplogApplier.applyOplogBatch(opCtx, {op}));
    ASSERT_EQUALS(op.getOpTime(), lastOpTime);

    const auto opsApplied = oplogApplier.getOperationsApplied();
    ASSERT_EQUALS(1U, opsApplied.size());
    const auto& opApplied = opsApplied.front();
    ASSERT_EQUALS(op.getEntry(), opApplied.getEntry());
    // "isForCappedCollection" is not parsed from raw oplog entry document.
    return opApplied.isForCappedCollection();
}

NamespaceString makeNamespace(std::string_view prefix, std::string_view suffix = "") {
    return NamespaceString::createNamespaceString_forTest(fmt::format(
        "{}.{}_{}{}", prefix, unittest::getSuiteName(), unittest::getTestName(), suffix));
}

TEST_F(
    OplogApplierImplTest,
    MultiApplyDoesNotSetOplogEntryIsForCappedCollectionWhenProcessingNonCappedCollectionInsertOperation) {
    NamespaceString nss = makeNamespace("local");
    ASSERT_FALSE(_testOplogEntryIsForCappedCollection(_opCtx.get(),
                                                      ReplicationCoordinator::get(_opCtx.get()),
                                                      getConsistencyMarkers(),
                                                      getStorageInterface(),
                                                      nss,
                                                      CollectionOptions()));
}

TEST_F(OplogApplierImplTest,
       MultiApplySetsOplogEntryIsForCappedCollectionWhenProcessingCappedCollectionInsertOperation) {
    NamespaceString nss = makeNamespace("local");
    ASSERT_TRUE(_testOplogEntryIsForCappedCollection(_opCtx.get(),
                                                     ReplicationCoordinator::get(_opCtx.get()),
                                                     getConsistencyMarkers(),
                                                     getStorageInterface(),
                                                     nss,
                                                     createOplogCollectionOptions()));
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncUsesApplyOplogEntryOrGroupedInsertsToApplyOperation) {
    NamespaceString nss = makeNamespace("local");
    auto op = makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss);

    std::vector<ApplierOperation> ops = {ApplierOperation{&op}};
    WorkerMultikeyPathInfo pathInfo;

    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kSecondary, false));
    const bool dataIsConsistent = true;
    ASSERT_OK(oplogApplier.applyOplogBatchPerWorker(_opCtx.get(), ops, pathInfo, dataIsConsistent));
    // Collection should be created after applyOplogEntryOrGroupedInserts() processes operation.
    ASSERT_TRUE(acquireCollForRead(_opCtx.get(), nss).exists());
}

TEST_F(OplogApplierImplTest,
       TxnTableUpdatesDoNotGetCoalescedForRetryableWritesAcrossDifferentTxnNumbers) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    const NamespaceString& nss = NamespaceString::createNamespaceString_forTest("test", "foo");
    repl::OpTime firstInsertOpTime(Timestamp(1, 0), 1);
    auto firstRetryableOp = makeInsertDocumentOplogEntryWithSessionInfo(
        firstInsertOpTime, nss, BSON("_id" << 1), sessionInfo);

    repl::OpTime secondInsertOpTime(Timestamp(2, 0), 1);
    sessionInfo.setTxnNumber(4);
    auto secondRetryableOp = makeInsertDocumentOplogEntryWithSessionInfo(
        secondInsertOpTime, nss, BSON("_id" << 2), sessionInfo);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    std::vector<std::vector<ApplierOperation>> writerVectors(
        workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    std::vector<OplogEntry> ops{firstRetryableOp, secondRetryableOp};
    oplogApplier.fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);
    // We expect a total of two derived ops - one for each distinct 'txnNumber'.
    ASSERT_EQUALS(2, derivedOps.size());
    ASSERT_EQUALS(1, derivedOps[0].size());
    ASSERT_EQUALS(1, derivedOps[1].size());
    const auto firstDerivedOp = derivedOps[0][0];
    ASSERT_EQUALS(firstInsertOpTime.getTimestamp(),
                  firstDerivedOp.getObject()["lastWriteOpTime"]["ts"].timestamp());
    ASSERT_EQUALS(NamespaceString::kSessionTransactionsTableNamespace, firstDerivedOp.getNss());
    ASSERT_EQUALS(*firstRetryableOp.getTxnNumber(),
                  firstDerivedOp.getObject()["txnNum"].numberInt());
    const auto secondDerivedOp = derivedOps[1][0];
    ASSERT_EQUALS(*secondRetryableOp.getTxnNumber(),
                  secondDerivedOp.getObject()["txnNum"].numberInt());
    ASSERT_EQUALS(NamespaceString::kSessionTransactionsTableNamespace, secondDerivedOp.getNss());
    ASSERT_EQUALS(secondInsertOpTime.getTimestamp(),
                  secondDerivedOp.getObject()["lastWriteOpTime"]["ts"].timestamp());
}

TEST_F(OplogApplierImplTest, TxnTableUpdatesGetCoalescedForRetryableWritesWithSameTxnNumber) {
    const NamespaceString& nss = NamespaceString::createNamespaceString_forTest("test", "foo");
    const auto sessionId = makeLogicalSessionIdForTest();
    std::vector<OplogEntry> insertOps;
    insertOps.push_back(
        makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 2), 1LL},
                                                              nss,
                                                              kUuid,
                                                              BSON("_id" << 0),
                                                              sessionId,
                                                              1,
                                                              {StmtId(0)},
                                                              OpTime()));
    insertOps.push_back(
        makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(5), 2), 1LL},
                                                              nss,
                                                              kUuid,
                                                              BSON("_id" << 1),
                                                              sessionId,
                                                              1,
                                                              {StmtId(1)},
                                                              insertOps[0].getOpTime()));
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    std::vector<std::vector<ApplierOperation>> writerVectors(
        workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    oplogApplier.fillWriterVectors_forTest(_opCtx.get(), &insertOps, &writerVectors, &derivedOps);

    // We expect exactly one derived op: a coalesced entry representing the last write.
    ASSERT_EQUALS(1, derivedOps.size());
    ASSERT_EQUALS(1, derivedOps[0].size());
    const auto firstDerivedOp = derivedOps[0][0];
    ASSERT_EQUALS(*insertOps[1].getTxnNumber(), firstDerivedOp.getObject()["txnNum"].numberInt());
    ASSERT_EQUALS(NamespaceString::kSessionTransactionsTableNamespace, firstDerivedOp.getNss());
    ASSERT_EQUALS(insertOps[1].getTimestamp(),
                  firstDerivedOp.getObject()["lastWriteOpTime"]["ts"].timestamp());
}

TEST_F(OplogApplierImplTest,
       TxnTableUpdatesDoNotGetCoalescedForRetryableWritesWithDisableTransactionUpdateCoalescing) {
    unittest::ServerParameterGuard ff("featureFlagDisableTransactionUpdateCoalescing", true);
    const NamespaceString& nss = NamespaceString::createNamespaceString_forTest("test", "foo");
    const auto sessionId = makeLogicalSessionIdForTest();
    std::vector<OplogEntry> insertOps;
    insertOps.push_back(
        makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 2), 1LL},
                                                              nss,
                                                              kUuid,
                                                              BSON("_id" << 0),
                                                              sessionId,
                                                              1,
                                                              {StmtId(0)},
                                                              OpTime()));
    insertOps.push_back(
        makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(5), 2), 1LL},
                                                              nss,
                                                              kUuid,
                                                              BSON("_id" << 1),
                                                              sessionId,
                                                              1,
                                                              {StmtId(1)},
                                                              insertOps[0].getOpTime()));
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    std::vector<std::vector<ApplierOperation>> writerVectors(
        workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    oplogApplier.fillWriterVectors_forTest(_opCtx.get(), &insertOps, &writerVectors, &derivedOps);

    // We expect a total of two derived operations, one corresponding to each applied op.
    ASSERT_EQUALS(2, derivedOps.size());
    ASSERT_EQUALS(1, derivedOps[0].size());
    ASSERT_EQUALS(1, derivedOps[1].size());
    const auto firstDerivedOp = derivedOps[0][0];
    ASSERT_EQUALS(insertOps[0].getTimestamp(),
                  firstDerivedOp.getObject()["lastWriteOpTime"]["ts"].timestamp());
    ASSERT_EQUALS(NamespaceString::kSessionTransactionsTableNamespace, firstDerivedOp.getNss());
    ASSERT_EQUALS(*insertOps[0].getTxnNumber(), firstDerivedOp.getObject()["txnNum"].numberInt());
    const auto secondDerivedOp = derivedOps[1][0];
    ASSERT_EQUALS(*insertOps[1].getTxnNumber(), secondDerivedOp.getObject()["txnNum"].numberInt());
    ASSERT_EQUALS(NamespaceString::kSessionTransactionsTableNamespace, secondDerivedOp.getNss());
    ASSERT_EQUALS(insertOps[1].getTimestamp(),
                  secondDerivedOp.getObject()["lastWriteOpTime"]["ts"].timestamp());
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsInsertDocumentIncludesTenantId) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const TenantId tid(OID::gen());
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.t");
    BSONObj doc = BSON("_id" << 0);

    repl::createCollection(_opCtx.get(), nss, {});

    auto op = makeOplogEntry(OpTypeEnum::kInsert, nss, boost::none, doc, boost::none);

    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(doc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsInsertDocumentIncorrectTenantId) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const auto commonNss("test.t"sv);
    const TenantId tid1(OID::gen());
    const TenantId tid2(OID::gen());
    const NamespaceString nssTenant1 =
        NamespaceString::createNamespaceString_forTest(tid1, commonNss);
    const NamespaceString nssTenant2 =
        NamespaceString::createNamespaceString_forTest(tid2, commonNss);
    BSONObj doc = BSON("_id" << 0);

    repl::createCollection(_opCtx.get(), nssTenant1, {});

    auto op = makeOplogEntry(OpTypeEnum::kInsert, nssTenant2, boost::none, doc, boost::none);

    ASSERT_THROWS(
        _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nssTenant2, false),
        ExceptionFor<ErrorCodes::NamespaceNotFound>);

    CollectionReader collectionReaderTenant1(_opCtx.get(), nssTenant1);
    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, collectionReaderTenant1.next().getStatus());

    ASSERT(!collectionExists(_opCtx.get(), nssTenant2));
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsDeleteDocumentIncludesTenantId) {
    const TenantId tid(OID::gen());
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.t");
    BSONObj doc = BSON("_id" << 0);

    repl::createCollection(_opCtx.get(), nss, CollectionOptions{});
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));

    auto op = makeOplogEntry(OpTypeEnum::kDelete, nss, boost::none);

    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);

    // Check that the doc actually got deleted.
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, collectionReader.next().getStatus());
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsDeleteDocumentIncorrectTenantId) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const auto commonNss("test.t"sv);
    const TenantId tid1(OID::gen());
    const TenantId tid2(OID::gen());
    const NamespaceString nssTenant1 =
        NamespaceString::createNamespaceString_forTest(tid1, commonNss);
    const NamespaceString nssTenant2 =
        NamespaceString::createNamespaceString_forTest(tid2, commonNss);
    BSONObj doc = BSON("_id" << 0);

    repl::createCollection(_opCtx.get(), nssTenant1, {});
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nssTenant1, {doc}, 0));

    auto op = makeOplogEntry(OpTypeEnum::kDelete, nssTenant2, boost::none);

    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nssTenant2, false);

    CollectionReader collectionReaderTenant1(_opCtx.get(), nssTenant1);
    ASSERT_BSONOBJ_EQ(doc, unittest::assertGet(collectionReaderTenant1.next()));

    ASSERT(!collectionExists(_opCtx.get(), nssTenant2));
}

// Steady state constraints are required for secondaries in order to avoid turning an insert into an
// upsert and masking duplicateKey errors.
TEST_F(OplogApplierImplTestEnableSteadyStateConstraints,
       applyOplogEntryOrGroupedInsertsUuidIncludesTenantId) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const auto commonNss("test.t"sv);
    const TenantId tid1(OID::gen());
    const TenantId tid2(OID::gen());
    const NamespaceString nssTenant1 =
        NamespaceString::createNamespaceString_forTest(tid1, commonNss);
    const NamespaceString nssTenant2 =
        NamespaceString::createNamespaceString_forTest(tid2, commonNss);
    BSONObj doc = BSON("_id" << 0);

    auto uuid1 = createCollectionWithUuid(_opCtx.get(), nssTenant1);
    auto uuid2 = createCollectionWithUuid(_opCtx.get(), nssTenant2);

    // Only insert on tenant1, such that we will cause a duplicate key error on one tenant but not
    // the other.
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nssTenant1, {doc}, 0));

    auto duplicateInsertOp = makeOplogEntry(OpTypeEnum::kInsert, nssTenant1, uuid1);
    auto successfulInsertOp = makeOplogEntry(OpTypeEnum::kInsert, nssTenant2, uuid2);

    _testApplyOplogEntryOrGroupedInsertsCrudOperation(
        ErrorCodes::DuplicateKey, duplicateInsertOp, nssTenant1, false);
    _testApplyOplogEntryOrGroupedInsertsCrudOperation(
        ErrorCodes::OK, successfulInsertOp, nssTenant2, true);
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsUpdateDocumentIncludesTenantId) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const TenantId tid(OID::gen());
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.t");
    BSONObj doc = BSON("_id" << 0);

    createCollection(_opCtx.get(), nss, {});
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));

    auto op = makeOplogEntry(repl::OpTypeEnum::kUpdate,
                             nss,
                             boost::none,
                             update_oplog_entry::makeDeltaOplogEntry(
                                 BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                             BSON("_id" << 0));

    _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nss, true);

    // Check that the doc exists in its new updated form.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, applyOplogEntryOrGroupedInsertsUpdateDocumentIncorrectTenantId) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    const auto commonNss("test.t"sv);
    const TenantId tid1(OID::gen());
    const TenantId tid2(OID::gen());
    const NamespaceString nssTenant1 =
        NamespaceString::createNamespaceString_forTest(tid1, commonNss);
    const NamespaceString nssTenant2 =
        NamespaceString::createNamespaceString_forTest(tid2, commonNss);
    BSONObj doc = BSON("_id" << 0);

    createCollection(_opCtx.get(), nssTenant1, {});
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nssTenant1, {doc}, 0));

    auto op = makeOplogEntry(repl::OpTypeEnum::kUpdate,
                             nssTenant2,
                             boost::none,
                             update_oplog_entry::makeDeltaOplogEntry(
                                 BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                             BSON("_id" << 0));

    ASSERT_THROWS(
        _testApplyOplogEntryOrGroupedInsertsCrudOperation(ErrorCodes::OK, op, nssTenant2, true),
        ExceptionFor<ErrorCodes::NamespaceNotFound>);

    CollectionReader collectionReaderTenant1(_opCtx.get(), nssTenant1);
    ASSERT_BSONOBJ_EQ(doc, unittest::assertGet(collectionReaderTenant1.next()));

    ASSERT(!collectionExists(_opCtx.get(), nssTenant2));
}

// A user with write access to the config database can store arbitrary documents in
// config.image_collection, so the  '_id' may not necessarily be a logical session id if a user has
// manually manipulated this collection. Make sure the secondary does not crash, and applies the
// change the same way the primary does, in this case.
TEST_F(OplogApplierImplTest, DeleteFromConfigImagesWithNonSessionIdKeyIsApplied) {
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);

    // The two key shapes from the finding.  They fail in different places and raise different
    // error codes, so both have to be covered.
    const std::vector<BSONObj> nonSessionIdKeys = {
        BSON("_id" << 1),                           // not a document at all
        BSON("_id" << BSON("notASessionId" << 1)),  // a document, but not a logical session id
    };

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    for (size_t i = 0; i < nonSessionIdKeys.size(); ++i) {
        const auto& key = nonSessionIdKeys[i];
        ASSERT_OK(getStorageInterface()->insertDocument(
            _opCtx.get(), NamespaceString::kConfigImagesNamespace, {key}, 0));

        auto deleteOp = makeOplogEntry(OpTime{{2, static_cast<unsigned>(i + 1)}, 1},
                                       repl::OpTypeEnum::kDelete,
                                       NamespaceString::kConfigImagesNamespace,
                                       configImagesUUID,
                                       key);

        ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {deleteOp}));

        CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                      NamespaceString::kConfigImagesNamespace);
        ASSERT_NOT_OK(collectionReaderConfigImages.next());
    }
}

TEST_F(OplogApplierImplTest, ApplySessionDeleteBeforeEarlierRetryableUpdate) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done first.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    Timestamp oldTs{1, 1};
    BSONObj existingRetryImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 1 << "ts" << oldTs
                                            << "invalidated" << true);
    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {existingRetryImage}, 0));
    OpTime updateOpTime{{2, 1}, 1};
    OpTime deleteOpTime{{2, 2}, 1};

    auto updateOp = makeOplogEntry(updateOpTime,
                                   repl::OpTypeEnum::kUpdate,
                                   nss,
                                   collUUID,
                                   update_oplog_entry::makeDeltaOplogEntry(BSON(
                                       doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                                   /*o2=*/BSON("_id" << 0),
                                   boost::none, /* fromMigrate*/
                                   sessionInfo,
                                   RetryImageEnum::kPreImage);

    auto deleteOp = makeOplogEntry(deleteOpTime,
                                   repl::OpTypeEnum::kDelete,
                                   NamespaceString::kConfigImagesNamespace,
                                   configImagesUUID,
                                   BSON("_id" << sessionId.toBSON()));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {updateOp, deleteOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    // We should have deleted the config.image_collection entry.
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, ApplySessionDeleteBeforeEarlierFirstRetryableUpdate) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done first.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    OpTime updateOpTime{{2, 1}, 1};
    OpTime deleteOpTime{{2, 2}, 1};

    auto updateOp = makeOplogEntry(updateOpTime,
                                   repl::OpTypeEnum::kUpdate,
                                   nss,
                                   collUUID,
                                   update_oplog_entry::makeDeltaOplogEntry(BSON(
                                       doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                                   /*o2=*/BSON("_id" << 0),
                                   boost::none, /* fromMigrate*/
                                   sessionInfo,
                                   RetryImageEnum::kPreImage);

    auto deleteOp = makeOplogEntry(deleteOpTime,
                                   repl::OpTypeEnum::kDelete,
                                   NamespaceString::kConfigImagesNamespace,
                                   configImagesUUID,
                                   BSON("_id" << sessionId.toBSON()));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {updateOp, deleteOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    // We should have deleted the config.image_collection entry.
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, ApplySessionDeleteAfterLaterRetryableUpdate) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done later.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("atest.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    Timestamp oldTs{1, 1};
    BSONObj existingRetryImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 1 << "ts" << oldTs
                                            << "invalidated" << true);
    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {existingRetryImage}, 0));
    OpTime updateOpTime{{2, 2}, 1};
    OpTime deleteOpTime{{2, 1}, 1};

    auto updateOp = makeOplogEntry(updateOpTime,
                                   repl::OpTypeEnum::kUpdate,
                                   nss,
                                   collUUID,
                                   update_oplog_entry::makeDeltaOplogEntry(BSON(
                                       doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                                   /*o2=*/BSON("_id" << 0),
                                   boost::none, /* fromMigrate*/
                                   sessionInfo,
                                   RetryImageEnum::kPreImage);

    auto deleteOp = makeOplogEntry(deleteOpTime,
                                   repl::OpTypeEnum::kDelete,
                                   NamespaceString::kConfigImagesNamespace,
                                   configImagesUUID,
                                   BSON("_id" << sessionId.toBSON()));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {deleteOp, updateOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    BSONObj expectedPreImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 2 << "ts"
                                          << updateOpTime.getTimestamp() << "imageKind"
                                          << "preImage"
                                          << "image" << BSON("_id" << 0) << "invalidated" << false);
    // We should have only the pre-image in the config.image_collection entry.
    ASSERT_BSONOBJ_EQ(expectedPreImage, unittest::assertGet(collectionReaderConfigImages.next()));
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, ApplySessionDeleteBeforeEarlierRetryableInternalTransactionUpdate) {
    const auto sessionId = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(
        boost::none, /* let helper generate parentLsid */
        TxnNumber(10));

    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done first.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    Timestamp oldTs{1, 1};
    BSONObj existingRetryImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 1 << "ts" << oldTs
                                            << "invalidated" << true);
    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {existingRetryImage}, 0));
    OpTime updateOpTime{{2, 1}, 1};
    OpTime deleteOpTime{{2, 2}, 1};

    auto applyOpsOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        updateOpTime,
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "u"
                           << "ns" << nss.ns_forTest() << "ui" << collUUID << "o"
                           << update_oplog_entry::makeDeltaOplogEntry(
                                  BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}")))
                           << "o2" << BSON("_id" << 0) << "needsRetryImage"
                           << "preImage"
                           << "stmtId" << 0))),
        sessionId,
        *sessionInfo.getTxnNumber(),
        {} /* no stmt id at outer level */,
        /*prevOpTime=*/OpTime());

    auto deleteOp = makeOplogEntry(deleteOpTime,
                                   repl::OpTypeEnum::kDelete,
                                   NamespaceString::kConfigImagesNamespace,
                                   configImagesUUID,
                                   BSON("_id" << sessionId.toBSON()));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {applyOpsOp, deleteOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    // We should have deleted the config.image_collection entry.
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, ApplySessionDeleteAfterLaterRetryableInternalTransactionUpdate) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done later.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("atest.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    Timestamp oldTs{1, 1};
    BSONObj existingRetryImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 1 << "ts" << oldTs
                                            << "invalidated" << true);
    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {existingRetryImage}, 0));
    OpTime updateOpTime{{2, 2}, 1};
    OpTime deleteOpTime{{2, 1}, 1};

    auto applyOpsOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        updateOpTime,
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "u"
                           << "ns" << nss.ns_forTest() << "ui" << collUUID << "o"
                           << update_oplog_entry::makeDeltaOplogEntry(
                                  BSON(doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}")))
                           << "o2" << BSON("_id" << 0) << "needsRetryImage"
                           << "preImage"
                           << "stmtId" << 0))),
        sessionId,
        *sessionInfo.getTxnNumber(),
        {} /* no stmt id at outer level */,
        /*prevOpTime=*/OpTime());

    auto deleteOp = makeOplogEntry(deleteOpTime,
                                   repl::OpTypeEnum::kDelete,
                                   NamespaceString::kConfigImagesNamespace,
                                   configImagesUUID,
                                   BSON("_id" << sessionId.toBSON()));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {deleteOp, applyOpsOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    BSONObj expectedPreImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 2 << "ts"
                                          << updateOpTime.getTimestamp() << "imageKind"
                                          << "preImage"
                                          << "image" << BSON("_id" << 0) << "invalidated" << false);
    // We should have only the pre-image in the config.image_collection entry.
    ASSERT_BSONOBJ_EQ(expectedPreImage, unittest::assertGet(collectionReaderConfigImages.next()));
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, ApplyApplyOpsSessionDeleteBeforeEarlierRetryableUpdate) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done first.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    Timestamp oldTs{1, 1};
    BSONObj existingRetryImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 1 << "ts" << oldTs
                                            << "invalidated" << true);
    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {existingRetryImage}, 0));
    OpTime updateOpTime{{2, 1}, 1};
    OpTime deleteOpTime{{2, 2}, 1};

    auto updateOp = makeOplogEntry(updateOpTime,
                                   repl::OpTypeEnum::kUpdate,
                                   nss,
                                   collUUID,
                                   update_oplog_entry::makeDeltaOplogEntry(BSON(
                                       doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                                   /*o2=*/BSON("_id" << 0),
                                   boost::none, /* fromMigrate*/
                                   sessionInfo,
                                   RetryImageEnum::kPreImage);

    auto applyOpsOp = makeCommandOplogEntry(
        deleteOpTime,
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "d"
                           << "ns" << redactTenant(NamespaceString::kConfigImagesNamespace) << "ui"
                           << configImagesUUID << "o" << BSON("_id" << sessionId.toBSON())))));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {updateOp, applyOpsOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    // We should have deleted the config.image_collection entry.
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

TEST_F(OplogApplierImplTest, ApplyApplyOpsSessionDeleteAfterLaterRetryableUpdate) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(2);

    // The namespace names here are significant.  We do a sort by namespace when we apply these
    // operations, which ensures the config.image_collection writes will be done later.
    auto configImagesUUID =
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kConfigImagesNamespace);
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("atest.t");
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto collUUID = createCollectionWithUuid(_opCtx.get(), nss);
    BSONObj doc = BSON("_id" << 0);
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(), nss, {doc}, 0));
    Timestamp oldTs{1, 1};
    BSONObj existingRetryImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 1 << "ts" << oldTs
                                            << "invalidated" << true);
    ASSERT_OK(getStorageInterface()->insertDocument(
        _opCtx.get(), NamespaceString::kConfigImagesNamespace, {existingRetryImage}, 0));
    OpTime updateOpTime{{2, 2}, 1};
    OpTime deleteOpTime{{2, 1}, 1};

    auto updateOp = makeOplogEntry(updateOpTime,
                                   repl::OpTypeEnum::kUpdate,
                                   nss,
                                   collUUID,
                                   update_oplog_entry::makeDeltaOplogEntry(BSON(
                                       doc_diff::kUpdateSectionFieldName << fromjson("{a: 1}"))),
                                   /*o2=*/BSON("_id" << 0),
                                   boost::none, /* fromMigrate*/
                                   sessionInfo,
                                   RetryImageEnum::kPreImage);

    auto applyOpsOp = makeCommandOplogEntry(
        deleteOpTime,
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "d"
                           << "ns" << redactTenant(NamespaceString::kConfigImagesNamespace) << "ui"
                           << configImagesUUID << "o" << BSON("_id" << sessionId.toBSON())))));

    setServerParameter("replWriterThreadCount", 1);
    setServerParameter("replWriterMinThreadCount", 1);
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {applyOpsOp, updateOp}));
    CollectionReader collectionReaderConfigImages(_opCtx.get(),
                                                  NamespaceString::kConfigImagesNamespace);
    BSONObj expectedPreImage = BSON("_id" << sessionId.toBSON() << "txnNum" << 2 << "ts"
                                          << updateOpTime.getTimestamp() << "imageKind"
                                          << "preImage"
                                          << "image" << BSON("_id" << 0) << "invalidated" << false);
    // We should have only the pre-image in the config.image_collection entry.
    ASSERT_BSONOBJ_EQ(expectedPreImage, unittest::assertGet(collectionReaderConfigImages.next()));
    ASSERT_NOT_OK(collectionReaderConfigImages.next());

    // The doc update should have gone through.
    BSONObj updatedDoc = BSON("_id" << 0 << "a" << 1);
    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(updatedDoc, unittest::assertGet(collectionReader.next()));
}

// TODO (SERVER-109556): Adjustments to suites coming from this ticket might result in a better
// candidate for this test's fixture.
TEST_F(OplogApplierImplTest, ApplyApplyOpsContainerOperations) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);

    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");

    auto storageEngine = serviceContext->getStorageEngine();
    auto ident = storageEngine->generateNewInternalIdent();
    auto ru = storageEngine->newRecoveryUnit();
    StorageWriteTransaction swt(*ru);
    auto trs = storageEngine->getEngine()->makeInternalRecordStore(*ru, ident, KeyFormat::String);
    swt.commit();

    auto k = BSONBinData("K", 1, BinDataGeneral);
    auto v = BSONBinData("V", 1, BinDataGeneral);

    const auto entryOpTime = nextOpTime();
    ASSERT(!entryOpTime.isNull());

    const BSONObj containerInsertOp =
        BSON("op" << "ci"
                  << "ns" << nss.ns_forTest() << "container" << ident << "o"
                  << BSON("k" << k << "v" << v) << "ts" << entryOpTime.getTimestamp());
    const BSONObj containerDeleteOp =
        BSON("op" << "cd"
                  << "ns" << nss.ns_forTest() << "container" << ident << "o" << BSON("k" << k)
                  << "ts" << entryOpTime.getTimestamp());

    BSONArray innerOps = BSON_ARRAY(containerInsertOp << containerDeleteOp);

    /**
     * o: {
     *   applyOps: [
     *     {
     *       op: "ci",
     *       ns: "<db>.<coll>",
     *       container: "<ident>",
     *       o: {k: <BinData>, v: <BinData>},
     *       ts: <entryOpTime>
     *     },
     *     {
     *       op: "cd",
     *       ns: "<db>.<coll>",
     *       container: "<ident>",
     *       o: {k: <BinData>},
     *       ts: <entryOpTime>
     *     }
     *   ]
     * }
     */
    BSONObj applyOpsCmd = BSON("applyOps" << innerOps);
    auto entry = makeCommandOplogEntry(entryOpTime, nss, applyOpsCmd, boost::none, boost::none);

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));
}

// TODO (SERVER-109556): Adjustments to suites coming from this ticket might result in a better
// candidate for this test's fixture.
TEST_F(OplogApplierImplTest, ApplyApplyOpsContainerUpdateOperation) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);

    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");

    auto storageEngine = serviceContext->getStorageEngine();
    auto ident = storageEngine->generateNewInternalIdent();
    auto ru = storageEngine->newRecoveryUnit();
    StorageWriteTransaction swt(*ru);
    auto trs = storageEngine->getEngine()->makeInternalRecordStore(*ru, ident, KeyFormat::String);
    swt.commit();

    auto k = BSONBinData("K", 1, BinDataGeneral);
    auto v1 = BSONBinData("V1", 2, BinDataGeneral);
    auto v2 = BSONBinData("V2", 2, BinDataGeneral);

    const auto entryOpTime = nextOpTime();
    ASSERT(!entryOpTime.isNull());

    const BSONObj containerInsertOp =
        BSON("op" << "ci"
                  << "ns" << nss.ns_forTest() << "container" << ident << "o"
                  << BSON("k" << k << "v" << v1) << "ts" << entryOpTime.getTimestamp());
    const BSONObj containerUpdateOp = BSON("op" << "cu"
                                                << "ns" << nss.ns_forTest() << "container" << ident
                                                << "o" << BSON("k" << k << "v" << v2 << "$v" << 1LL)
                                                << "ts" << entryOpTime.getTimestamp());

    BSONArray innerOps = BSON_ARRAY(containerInsertOp << containerUpdateOp);

    /**
     * o: {
     *   applyOps: [
     *     {
     *       op: "ci",
     *       ns: "<db>.<coll>",
     *       container: "<ident>",
     *       o: {k: <BinData>, v: <BinData>},
     *       ts: <entryOpTime>
     *     },
     *     {
     *       op: "cu",
     *       ns: "<db>.<coll>",
     *       container: "<ident>",
     *       o: {k: <BinData>, v: <BinData>, $v: 1},
     *       ts: <entryOpTime>
     *     }
     *   ]
     * }
     */
    BSONObj applyOpsCmd = BSON("applyOps" << innerOps);
    auto entry = makeCommandOplogEntry(entryOpTime, nss, applyOpsCmd, boost::none, boost::none);

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));
}

// TODO (SERVER-109556): Adjustments to suites coming from this ticket might result in a better
// candidate for this test's fixture.
TEST_F(OplogApplierImplTest, ApplyContainerOperations) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);

    auto nss = NamespaceString::createNamespaceString_forTest("test.t");

    auto storageEngine = serviceContext->getStorageEngine();
    auto ident = storageEngine->generateNewInternalIdent();
    auto ru = storageEngine->newRecoveryUnit();
    StorageWriteTransaction swt(*ru);
    auto trs = storageEngine->getEngine()->makeInternalRecordStore(*ru, ident, KeyFormat::String);
    swt.commit();

    auto k = BSONBinData("K", 1, BinDataGeneral);
    auto v = BSONBinData("V", 1, BinDataGeneral);
    auto insertEntry = makeContainerInsertOplogEntry(nextOpTime(), ident, k, v);
    auto deleteEntry = makeContainerDeleteOplogEntry(nextOpTime(), ident, k);

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&insertEntry}, OplogApplication::Mode::kSecondary));

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&deleteEntry}, OplogApplication::Mode::kSecondary));
}

// TODO (SERVER-109556): Adjustments to suites coming from this ticket might result in a better
// candidate for this test's fixture.
TEST_F(OplogApplierImplTest, ApplyContainerUpdateOperation) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);

    auto nss = NamespaceString::createNamespaceString_forTest("test.t");

    auto storageEngine = serviceContext->getStorageEngine();
    auto ident = storageEngine->generateNewInternalIdent();
    auto ru = storageEngine->newRecoveryUnit();
    StorageWriteTransaction swt(*ru);
    auto trs = storageEngine->getEngine()->makeInternalRecordStore(*ru, ident, KeyFormat::String);
    swt.commit();

    auto k = BSONBinData("K", 1, BinDataGeneral);
    auto v1 = BSONBinData("V1", 2, BinDataGeneral);
    auto v2 = BSONBinData("V2", 2, BinDataGeneral);
    auto insertEntry = makeContainerInsertOplogEntry(nextOpTime(), ident, k, v1);
    auto updateEntry = makeContainerUpdateOplogEntry(nextOpTime(), ident, k, v2);

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&insertEntry}, OplogApplication::Mode::kSecondary));

    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&updateEntry}, OplogApplication::Mode::kSecondary));
}

TEST_F(OplogApplierImplTest, ContainerOplogEntryHashesOnKey) {
    auto nss = NamespaceString::createNamespaceString_forTest("test.hash");
    auto ident1 = serviceContext->getStorageEngine()->generateNewInternalIdent();
    auto ident2 = serviceContext->getStorageEngine()->generateNewInternalIdent();
    auto k1 = BSONBinData("K", 1, BinDataGeneral);
    auto k2 = BSONBinData("K", 2, BinDataGeneral);
    auto v = BSONBinData("V", 1, BinDataGeneral);

    auto insertEntry1 = makeContainerInsertOplogEntry(nextOpTime(), ident1, k1, v);
    auto insertEntry2 = makeContainerInsertOplogEntry(nextOpTime(), ident2, k1, v);
    auto deleteEntry1 = makeContainerDeleteOplogEntry(nextOpTime(), ident1, k1);
    auto deleteEntry2 = makeContainerDeleteOplogEntry(nextOpTime(), ident1, k2);

    CachedCollectionProperties collPropertiesCache;
    uint32_t id1 =
        OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &insertEntry1, &collPropertiesCache);
    uint32_t id2 =
        OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &deleteEntry1, &collPropertiesCache);
    uint32_t id3 =
        OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &deleteEntry2, &collPropertiesCache);
    uint32_t id4 =
        OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &insertEntry2, &collPropertiesCache);
    ASSERT_EQUALS(id1, id2);
    ASSERT_NOT_EQUALS(id1, id3);
    ASSERT_NOT_EQUALS(id1, id4);
}

TEST_F(OplogApplierImplTest, ContainerUpdateOplogEntryHashesOnKey) {
    auto nss = NamespaceString::createNamespaceString_forTest("test.hash");
    auto ident1 = serviceContext->getStorageEngine()->generateNewInternalIdent();
    auto ident2 = serviceContext->getStorageEngine()->generateNewInternalIdent();
    auto k1 = BSONBinData("K", 1, BinDataGeneral);
    auto k2 = BSONBinData("K", 2, BinDataGeneral);
    auto v = BSONBinData("V", 1, BinDataGeneral);

    auto insertEntry = makeContainerInsertOplogEntry(nextOpTime(), ident1, k1, v);
    auto updateEntry = makeContainerUpdateOplogEntry(nextOpTime(), ident1, k1, v);
    auto updateDiffKeyEntry = makeContainerUpdateOplogEntry(nextOpTime(), ident1, k2, v);
    auto updateDiffIdentEntry = makeContainerUpdateOplogEntry(nextOpTime(), ident2, k1, v);

    CachedCollectionProperties collPropertiesCache;
    uint32_t insertHash =
        OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &insertEntry, &collPropertiesCache);
    uint32_t updateHash =
        OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &updateEntry, &collPropertiesCache);
    uint32_t updateDiffKeyHash = OplogApplierUtils::getOplogEntryHash(
        _opCtx.get(), &updateDiffKeyEntry, &collPropertiesCache);
    uint32_t updateDiffIdentHash = OplogApplierUtils::getOplogEntryHash(
        _opCtx.get(), &updateDiffIdentEntry, &collPropertiesCache);

    // Update on the same key should hash the same as insert on that key.
    ASSERT_EQUALS(insertHash, updateHash);
    // Updates on different keys should hash differently.
    ASSERT_NOT_EQUALS(updateHash, updateDiffKeyHash);
    // Updates on the same key but different idents should hash differently.
    ASSERT_NOT_EQUALS(updateHash, updateDiffIdentHash);
}

class MultiOplogEntryOplogApplierImplTest : public OplogApplierImplTest {
public:
    MultiOplogEntryOplogApplierImplTest()
        : _nss1(NamespaceString::createNamespaceString_forTest("test.preptxn1")),
          _nss2(NamespaceString::createNamespaceString_forTest("test.preptxn2")),
          _txnNum(1) {}

protected:
    void setUp() override {
        OplogApplierImplTest::setUp();
        const NamespaceString cmdNss =
            NamespaceString::createNamespaceString_forTest("admin", "$cmd");

        _uuid1 = createCollectionWithUuid(_opCtx.get(), _nss1);
        _uuid2 = createCollectionWithUuid(_opCtx.get(), _nss2);
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);

        _lsid = makeLogicalSessionId(_opCtx.get());

        _insertOp1 = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 1), 1LL},
            cmdNss,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                    << "o" << BSON("_id" << 1)))
                            << "partialTxn" << true),
            _lsid,
            _txnNum,
            {StmtId(0)},
            OpTime());
        _insertOp2 = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 2), 1LL},
            cmdNss,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss2.ns_forTest() << "ui" << *_uuid2
                                                    << "o" << BSON("_id" << 2)))
                            << "partialTxn" << true),
            _lsid,
            _txnNum,
            {StmtId(1)},
            _insertOp1->getOpTime());
        _commitOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 3), 1LL},
            cmdNss,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss2.ns_forTest() << "ui" << *_uuid2
                                                    << "o" << BSON("_id" << 3)))),
            _lsid,
            _txnNum,
            {StmtId(2)},
            _insertOp2->getOpTime());
        _opObserver->onInsertsFn =
            [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
                std::lock_guard<std::mutex> lock(_insertMutex);
                if (nss == _nss1 || nss == _nss2 ||
                    nss == NamespaceString::kSessionTransactionsTableNamespace) {
                    // Storing the inserted documents in a sorted data structure to make checking
                    // for valid results easier. The inserts will be performed by different threads
                    // and there's no guarantee of the order.
                    _insertedDocs[nss].insert(docs.begin(), docs.end());
                } else if (!nss.isOplog()) {  // Allow insertion of documents into the oplog via
                                              // insertDocument for some tests in this file
                    FAIL("Unexpected insert")
                        << " into " << nss.toStringForErrorMsg() << " first doc: " << docs.front();
                }
            };

        _workerPool = makeReplWorkerPool();
    }

    void tearDown() override {
        OplogApplierImplTest::tearDown();
    }

    void checkTxnTable(const LogicalSessionId& lsid,
                       const TxnNumber& txnNum,
                       const repl::OpTime& expectedOpTime,
                       Date_t expectedWallClock,
                       boost::optional<repl::OpTime> expectedStartOpTime,
                       boost::optional<DurableTxnStateEnum> expectedState) {
        repl::checkTxnTable(_opCtx.get(),
                            lsid,
                            txnNum,
                            expectedOpTime,
                            expectedWallClock,
                            expectedStartOpTime,
                            expectedState);
    }

protected:
    NamespaceString _nss1;
    NamespaceString _nss2;
    boost::optional<UUID> _uuid1;
    boost::optional<UUID> _uuid2;
    LogicalSessionId _lsid;
    TxnNumber _txnNum;
    boost::optional<OplogEntry> _insertOp1, _insertOp2;
    boost::optional<OplogEntry> _commitOp;
    std::map<NamespaceString, SimpleBSONObjSet> _insertedDocs;
    std::unique_ptr<ThreadPool> _workerPool;

private:
    std::mutex _insertMutex;
};

TEST_F(MultiOplogEntryOplogApplierImplTest, MultiApplyUnpreparedTransactionSeparate) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Apply a batch with only the first operation.  This should result in the first oplog entry
    // being put in the oplog and updating the transaction table, but not actually being applied
    // because they are part of a pending transaction.
    const auto expectedStartOpTime = _insertOp1->getOpTime();
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_BSONOBJ_EQ(getLastOplogDoc(), _insertOp1->getEntry().toBSON());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _insertOp1->getOpTime(),
                  _insertOp1->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Apply a batch with only the second operation.  This should result in the second oplog entry
    // being put in the oplog, but with no effect because the operation is part of a pending
    // transaction.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp2}));
    ASSERT_EQ(2U, getOplogSize());
    ASSERT_BSONOBJ_EQ(getLastOplogDoc(), _insertOp2->getEntry().toBSON());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    // The transaction table should not have been updated for partialTxn operations that are not the
    // first in a transaction.
    checkTxnTable(_lsid,
                  _txnNum,
                  _insertOp1->getOpTime(),
                  _insertOp1->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Apply a batch with only the commit.  This should result in the commit being put in the
    // oplog, and the two previous entries being applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitOp}));
    ASSERT_EQ(3U, getOplogSize());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    ASSERT_BSONOBJ_EQ(getLastOplogDoc(), _commitOp->getEntry().toBSON());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitOp->getOpTime(),
                  _commitOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryOplogApplierImplTest, MultiApplyUnpreparedTransactionAllAtOnce) {
    // Skipping writes to oplog proves we're testing the code path which does not rely on reading
    // the oplog.
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kStableRecovering),
        _workerPool.get());

    // Apply both inserts and the commit in a single batch.  We expect no oplog entries to
    // be inserted (because we've set skipWritesToOplog), and both entries to be committed.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1, *_insertOp2, *_commitOp}));
    ASSERT_EQ(0U, getOplogSize());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitOp->getOpTime(),
                  _commitOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryOplogApplierImplTest, MultiApplyUnpreparedTransactionTwoBatches) {
    // Tests an unprepared transaction with ops both in the batch with the commit and prior
    // batches.
    // Populate transaction with 4 linked inserts, one in nss2 and the others in nss1.
    std::vector<OplogEntry> insertOps;
    std::vector<BSONObj> insertDocs;

    const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin", "$cmd");
    for (int i = 0; i < 4; i++) {
        insertDocs.push_back(BSON("_id" << i));
        insertOps.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), i + 1), 1LL},
            cmdNss,
            BSON("applyOps"
                 << BSON_ARRAY(BSON(
                        "op" << "i"
                             << "ns" << (i == 1 ? _nss2.ns_forTest() : _nss1.ns_forTest()) << "ui"
                             << (i == 1 ? *_uuid2 : *_uuid1) << "o" << insertDocs.back()))
                 << "partialTxn" << true),
            _lsid,
            _txnNum,
            {StmtId(i)},
            i == 0 ? OpTime() : insertOps.back().getOpTime()));
    }
    auto commitOp = makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 5), 1LL},
                                                                   cmdNss,
                                                                   BSON("applyOps" << BSONArray()),
                                                                   _lsid,
                                                                   _txnNum,
                                                                   {StmtId(4)},
                                                                   insertOps.back().getOpTime());

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Insert the first entry in its own batch.  This should result in the oplog entry being written
    // but the entry should not be applied as it is part of a pending transaction.
    const auto expectedStartOpTime = insertOps[0].getOpTime();
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOps[0]}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_EQ(0U, _insertedDocs[_nss1].size());
    ASSERT_EQ(0U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  insertOps[0].getOpTime(),
                  insertOps[0].getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Insert the rest of the entries, including the commit.  These entries should be added to the
    // oplog, and all the entries including the first should be applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(),
                                           {insertOps[1], insertOps[2], insertOps[3], commitOp}));
    ASSERT_EQ(5U, getOplogSize());
    ASSERT_EQ(3U, _insertedDocs[_nss1].size());
    ASSERT_EQ(1U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  commitOp.getOpTime(),
                  commitOp.getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);

    // Check that we inserted the expected documents
    auto nss1It = _insertedDocs[_nss1].begin();
    ASSERT_BSONOBJ_EQ(insertDocs[0], *(nss1It++));
    ASSERT_BSONOBJ_EQ(insertDocs[1], *_insertedDocs[_nss2].begin());
    ASSERT_BSONOBJ_EQ(insertDocs[2], *(nss1It++));
    ASSERT_BSONOBJ_EQ(insertDocs[3], *(nss1It++));
}

OplogEntry addMultiOpType(OplogEntry op, MultiOplogEntryType multiOpType) {
    return unittest::assertGet(OplogEntry::parse(op.getEntry().toBSON().addField(
        BSON(OplogEntry::kMultiOpTypeFieldName << multiOpType).firstElement())));
}

TEST_F(MultiOplogEntryOplogApplierImplTest, MultiApplyTwoTransactionsOneBatch) {
    // Tests that two transactions on the same session ID in the same batch both
    // apply correctly.
    TxnNumber txnNum1(1);
    TxnNumber txnNum2(2);


    std::vector<OplogEntry> insertOps1, insertOps2;
    const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin", "$cmd");
    insertOps1.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 1), 1LL},
        cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                << "o" << BSON("_id" << 1)))
                        << "partialTxn" << true),
        _lsid,
        txnNum1,
        {StmtId(0)},
        OpTime()));
    insertOps1.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 2), 1LL},
        cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                << "o" << BSON("_id" << 2)))
                        << "partialTxn" << true),

        _lsid,
        txnNum1,
        {StmtId(1)},
        insertOps1.back().getOpTime()));
    insertOps2.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(2), 1), 1LL},
        cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                << "o" << BSON("_id" << 3)))
                        << "partialTxn" << true),
        _lsid,
        txnNum2,
        {StmtId(0)},
        OpTime()));
    insertOps2.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(2), 2), 1LL},
        cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                << "o" << BSON("_id" << 4)))
                        << "partialTxn" << true),
        _lsid,
        txnNum2,
        {StmtId(1)},
        insertOps2.back().getOpTime()));
    auto commitOp1 = makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 3), 1LL},
                                                                    _nss1,
                                                                    BSON("applyOps" << BSONArray()),
                                                                    _lsid,
                                                                    txnNum1,
                                                                    {StmtId(2)},
                                                                    insertOps1.back().getOpTime());
    auto commitOp2 = makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(2), 3), 1LL},
                                                                    _nss1,
                                                                    BSON("applyOps" << BSONArray()),
                                                                    _lsid,
                                                                    txnNum2,
                                                                    {StmtId(2)},
                                                                    insertOps2.back().getOpTime());

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Note the insert counter so we can check it later.  It is necessary to use globalOpCounters()
    // as inserts are idempotent so we will not detect duplicate inserts just by checking inserts in
    // the opObserver.
    int insertsBefore = replOpCounters().inserts->value();
    // Insert all the oplog entries in one batch.  All inserts should be executed, in order, exactly
    // once.
    ASSERT_OK(oplogApplier.applyOplogBatch(
        _opCtx.get(),
        {insertOps1[0], insertOps1[1], commitOp1, insertOps2[0], insertOps2[1], commitOp2}));
    ASSERT_EQ(6U, getOplogSize());
    ASSERT_EQ(4, replOpCounters().inserts->value() - insertsBefore);
    ASSERT_EQ(4U, _insertedDocs[_nss1].size());
    checkTxnTable(_lsid,
                  txnNum2,
                  commitOp2.getOpTime(),
                  commitOp2.getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);

    // Check docs in nss1.
    auto nss1It = _insertedDocs[_nss1].begin();
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *(nss1It++));
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), *(nss1It++));
    ASSERT_BSONOBJ_EQ(BSON("_id" << 3), *(nss1It++));
    ASSERT_BSONOBJ_EQ(BSON("_id" << 4), *(nss1It++));
}

TEST_F(MultiOplogEntryOplogApplierImplTest, MultiApplyNontransactionalRetryableWriteLastInsert) {
    // Tests a retryable write with two oplog entries, where the first is an applyOps and the
    // second is an actual insert.  These should be applied nontransactionally.  The applyOps
    // writes one document to nss1 and one to nss2, the insert writes one document to nss1.
    std::vector<OplogEntry> insertOps;
    std::vector<BSONObj> insertDocs;

    const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin", "$cmd");
    insertDocs.push_back(BSON("_id" << 0));
    insertDocs.push_back(BSON("_id" << 1));
    insertDocs.push_back(BSON("_id" << 2));
    auto applyOpsBson =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                << "o" << insertDocs[0])
                                      << BSON("op" << "i"
                                                   << "ns" << _nss2.ns_forTest() << "ui" << *_uuid2
                                                   << "o" << insertDocs[1])));
    auto applyOpsOp = addMultiOpType(
        makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 1), 1LL},
                                                       cmdNss,
                                                       applyOpsBson,
                                                       _lsid,
                                                       _txnNum,
                                                       {StmtId(0), StmtId(1)},
                                                       OpTime()),
        MultiOplogEntryType::kApplyOpsAppliedSeparately);
    auto singleInsertOp =
        makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 2), 1LL},
                                                              _nss1,
                                                              *_uuid1,
                                                              insertDocs[2],
                                                              _lsid,
                                                              _txnNum,
                                                              {StmtId(2)},
                                                              applyOpsOp.getOpTime());
    insertOps.push_back(singleInsertOp);

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Insert the applyops entry in its own batch.  This should result in the oplog entry being
    // written and the operations being applied.
    const auto expectedStartOpTime = boost::none;  // Retryable writes don't have a startOpTime
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {applyOpsOp}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(1U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  applyOpsOp.getOpTime(),
                  applyOpsOp.getWallClockTime(),
                  expectedStartOpTime,
                  boost::none);

    // Insert the insert entry in its own batch.  This should result in the insert entry being
    // written and the operations being applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {singleInsertOp}));
    ASSERT_EQ(2U, getOplogSize());
    ASSERT_EQ(2U, _insertedDocs[_nss1].size());
    ASSERT_EQ(1U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  singleInsertOp.getOpTime(),
                  singleInsertOp.getWallClockTime(),
                  expectedStartOpTime,
                  boost::none);

    auto nss1It = _insertedDocs[_nss1].begin();
    auto nss2It = _insertedDocs[_nss2].begin();
    ASSERT_BSONOBJ_EQ(insertDocs[0], *(nss1It++));
    ASSERT_BSONOBJ_EQ(insertDocs[1], *(nss2It++));
    ASSERT_BSONOBJ_EQ(insertDocs[2], *(nss1It++));
}

TEST_F(MultiOplogEntryOplogApplierImplTest, MultiApplyNontransactionalRetryableWriteThreeEntries) {
    // Tests a retryable write with three oplog entries. These should be applied nontransactionally.
    // Populate oplog entries with 6 inserts, three in nss1 and three in nss2.
    std::vector<OplogEntry> insertOps;
    std::vector<BSONObj> insertDocs;

    const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin", "$cmd");
    for (int i = 0; i < 6; i += 2) {
        insertDocs.push_back(BSON("_id" << i));
        insertDocs.push_back(BSON("_id" << (i + 1)));
        auto applyOpsBson =
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                    << "o" << insertDocs[i])
                                          << BSON("op" << "i"
                                                       << "ns" << _nss2.ns_forTest() << "ui"
                                                       << *_uuid2 << "o" << insertDocs[i + 1])));
        insertOps.push_back(addMultiOpType(makeCommandOplogEntryWithSessionInfoAndStmtIds(
                                               {Timestamp(Seconds(1), i + 1), 1LL},
                                               cmdNss,
                                               applyOpsBson,
                                               _lsid,
                                               _txnNum,
                                               {StmtId(i), StmtId(i + 1)},
                                               i == 0 ? OpTime() : insertOps.back().getOpTime()),
                                           MultiOplogEntryType::kApplyOpsAppliedSeparately));
    }

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Insert the first entry in its own batch.  This should result in the oplog entry being written
    // and the operations being applied.
    const auto expectedStartOpTime = boost::none;  // Retryable writes don't have a startOpTime
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOps[0]}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(1U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  insertOps[0].getOpTime(),
                  insertOps[0].getWallClockTime(),
                  expectedStartOpTime,
                  boost::none);

    // Insert the second entry in its own batch.  This should result in the oplog entry being
    // written and the operations being applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOps[1]}));
    ASSERT_EQ(2U, getOplogSize());
    ASSERT_EQ(2U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  insertOps[1].getOpTime(),
                  insertOps[1].getWallClockTime(),
                  expectedStartOpTime,
                  boost::none);

    // Insert the last entry. This should result in the oplog entry being
    // written and the operations being applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOps[2]}));
    ASSERT_EQ(3U, getOplogSize());
    ASSERT_EQ(3U, _insertedDocs[_nss1].size());
    ASSERT_EQ(3U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  insertOps[2].getOpTime(),
                  insertOps[2].getWallClockTime(),
                  expectedStartOpTime,
                  boost::none);

    // Check that we inserted the expected documents
    auto nss1It = _insertedDocs[_nss1].begin();
    auto nss2It = _insertedDocs[_nss2].begin();
    ASSERT_BSONOBJ_EQ(insertDocs[0], *(nss1It++));
    ASSERT_BSONOBJ_EQ(insertDocs[1], *(nss2It++));
    ASSERT_BSONOBJ_EQ(insertDocs[2], *(nss1It++));
    ASSERT_BSONOBJ_EQ(insertDocs[3], *(nss2It++));
    ASSERT_BSONOBJ_EQ(insertDocs[4], *(nss1It++));
    ASSERT_BSONOBJ_EQ(insertDocs[5], *(nss2It++));
}

/**
 * Fixture for the boundary between two statements of one retryable write, where the second
 * statement's applyOps chain links back to the first statement's terminal entry.
 *
 * The fixture's own observer records into a set, which would hide an operation being applied
 * twice, so these tests count every applied insert instead.
 */
class RetryableAtomicBatchBoundaryTest : public MultiOplogEntryOplogApplierImplTest {
protected:
    void setUp() override {
        MultiOplogEntryOplogApplierImplTest::setUp();
        _opObserver->onInsertsFn = [this](OperationContext*,
                                          const NamespaceString& nss,
                                          const std::vector<BSONObj>& docs) {
            if (nss != _nss1 && nss != _nss2) {
                return;
            }
            std::lock_guard<std::mutex> lock(_appliedMutex);
            _applied.insert(_applied.end(), docs.begin(), docs.end());
        };
    }

    OplogEntry makeAtomicBatchEntry(Timestamp ts,
                                    const NamespaceString& nss,
                                    const UUID& uuid,
                                    int docId,
                                    std::vector<StmtId> stmtIds,
                                    OpTime prevOpTime,
                                    bool partial,
                                    boost::optional<long long> count = boost::none) {
        BSONObjBuilder command;
        command.append("applyOps",
                       BSON_ARRAY(BSON("op" << "i"
                                            << "ns" << nss.ns_forTest() << "ui" << uuid << "o"
                                            << BSON("_id" << docId))));
        if (partial) {
            command.append("partialTxn", true);
        }
        if (count) {
            command.append("count", *count);
        }
        return addMultiOpType(makeCommandOplogEntryWithSessionInfoAndStmtIds(
                                  {ts, 1LL},
                                  NamespaceString::createNamespaceString_forTest("admin", "$cmd"),
                                  command.obj(),
                                  _lsid,
                                  _txnNum,
                                  std::move(stmtIds),
                                  prevOpTime),
                              MultiOplogEntryType::kApplyOpsAppliedAtomically);
    }

    std::vector<BSONObj> takeApplied() {
        std::lock_guard<std::mutex> lock(_appliedMutex);
        auto applied = _applied;
        std::sort(
            applied.begin(), applied.end(), SimpleBSONObjComparator::kInstance.makeLessThan());
        return applied;
    }

    std::unique_ptr<OplogApplierImpl> makeApplier(NoopOplogApplierObserver* observer) {
        return std::make_unique<OplogApplierImpl>(
            nullptr,  // executor
            nullptr,  // oplogBuffer
            observer,
            ReplicationCoordinator::get(_opCtx.get()),
            getConsistencyMarkers(),
            getStorageInterface(),
            repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
            _workerPool.get());
    }

private:
    std::mutex _appliedMutex;
    std::vector<BSONObj> _applied;
};

TEST_F(RetryableAtomicBatchBoundaryTest, SingleEntryBatchLinkedToPreviousStatementSkipsChainWalk) {
    // A single-entry batch (no 'count') must extract its op directly, not walk. The link points at
    // an optime never written, so any walk fails loudly rather than silently stopping.
    const OpTime neverWritten({Timestamp(Seconds(1), 1), 1LL});
    auto stmt1 = makeAtomicBatchEntry(Timestamp(Seconds(1), 2),
                                      _nss1,
                                      *_uuid1,
                                      /*docId=*/1,
                                      {StmtId(1)},
                                      neverWritten,
                                      /*partial=*/false);

    NoopOplogApplierObserver observer;
    auto oplogApplier = makeApplier(&observer);

    ASSERT_OK(oplogApplier->applyOplogBatch(_opCtx.get(), {stmt1}));
    ASSERT_EQ(1U, getOplogSize());

    auto applied = takeApplied();
    ASSERT_EQ(1U, applied.size());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), applied[0]);
}

TEST_F(RetryableAtomicBatchBoundaryTest, MultiEntryBatchDoesNotWalkIntoTruncatedPreviousStatement) {
    // A multi-entry batch whose previous statement has been truncated (the link points at an
    // optime never written). Applying each entry in its own batch leaves the partial cache cold, so
    // the terminal reads the chain from the oplog and must stop by 'count' before the missing
    // predecessor.
    const OpTime truncatedPrevStatement({Timestamp(Seconds(1), 1), 1LL});
    auto stmt1First = makeAtomicBatchEntry(Timestamp(Seconds(1), 2),
                                           _nss1,
                                           *_uuid1,
                                           /*docId=*/1,
                                           {StmtId(1)},
                                           truncatedPrevStatement /* link to a gone statement */,
                                           /*partial=*/true);
    auto stmt1Terminal = makeAtomicBatchEntry(Timestamp(Seconds(1), 3),
                                              _nss2,
                                              *_uuid2,
                                              /*docId=*/2,
                                              {} /* stmtId op sits in the first entry */,
                                              stmt1First.getOpTime(),
                                              /*partial=*/false,
                                              2 /* count: two ops across the batch */);

    NoopOplogApplierObserver observer;
    auto oplogApplier = makeApplier(&observer);

    ASSERT_OK(oplogApplier->applyOplogBatch(_opCtx.get(), {stmt1First}));
    ASSERT_EQ(0U, takeApplied().size());

    // The terminal collects exactly this batch's two operations, not the truncated predecessor.
    ASSERT_OK(oplogApplier->applyOplogBatch(_opCtx.get(), {stmt1Terminal}));

    auto applied = takeApplied();
    ASSERT_EQ(2U, applied.size());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), applied[0]);
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), applied[1]);
}

TEST_F(RetryableAtomicBatchBoundaryTest, NonTerminalEntryDoesNotUpdateSessionRecord) {
    // A non-terminal entry of a retryable atomic batch is buffered, not applied, so it must not
    // write or advance the session's config.transactions record. Otherwise a chain that is only
    // partially present would leave a session record pointing at operations that were never
    // applied, and a retry could be treated as already executed.
    const OpTime prevStatement({Timestamp(Seconds(1), 1), 1LL});
    auto stmt1First = makeAtomicBatchEntry(Timestamp(Seconds(1), 2),
                                           _nss1,
                                           *_uuid1,
                                           1 /* docId */,
                                           {StmtId(1)} /* the stmtId op sits in the first entry */,
                                           prevStatement,
                                           true /* partial */);
    auto stmt1Terminal = makeAtomicBatchEntry(Timestamp(Seconds(1), 3),
                                              _nss2,
                                              *_uuid2,
                                              2 /* docId */,
                                              {},
                                              stmt1First.getOpTime(),
                                              false /* partial */,
                                              2 /* count: two ops across the batch */);

    NoopOplogApplierObserver observer;
    auto oplogApplier = makeApplier(&observer);

    ASSERT_OK(oplogApplier->applyOplogBatch(_opCtx.get(), {stmt1First}));
    ASSERT_EQ(0U, takeApplied().size());
    {
        DBDirectClient client(_opCtx.get());
        auto result = client.findOne(NamespaceString::kSessionTransactionsTableNamespace,
                                     BSON(SessionTxnRecord::kSessionIdFieldName << _lsid.toBSON()));
        ASSERT_TRUE(result.isEmpty())
            << "non-terminal entry must not write a config.transactions record: " << result;
    }

    // The terminal entry applies the whole batch and records the session at its own optime.
    ASSERT_OK(oplogApplier->applyOplogBatch(_opCtx.get(), {stmt1Terminal}));
    auto applied = takeApplied();
    ASSERT_EQ(2U, applied.size());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), applied[0]);
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), applied[1]);
    checkTxnTable(_lsid,
                  _txnNum,
                  stmt1Terminal.getOpTime(),
                  stmt1Terminal.getWallClockTime(),
                  boost::none,
                  boost::none);
}

class MultiOplogEntryOplogApplierImplTestMultitenant : public OplogApplierImplTest {
public:
    MultiOplogEntryOplogApplierImplTestMultitenant()
        : _tenantId(OID::gen()),
          _nss(NamespaceString::createNamespaceString_forTest(_tenantId, "test.preptxn")),
          _cmdNss(NamespaceString::createNamespaceString_forTest(_tenantId, "admin", "$cmd")),
          _txnNum(1) {}

protected:
    void setUp() override {
        OplogApplierImplTest::setUp();

        createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);

        _uuid = UUID::gen();
        _lsid = makeLogicalSessionId(_opCtx.get());

        _opObserver->onCreateCollectionFn = [&](OperationContext* opCtx,
                                                const NamespaceString& collNss,
                                                const CollectionOptions&,
                                                const BSONObj&,
                                                const boost::optional<CreateCollCatalogIdentifier>&,
                                                bool recordIdsReplicated) {
            std::lock_guard<std::mutex> lock(_mutex);
            if (collNss == _nss || collNss == NamespaceString::kSessionTransactionsTableNamespace) {
                // Storing the documents in a sorted data structure to make checking for valid
                // results easier. The inserts will be performed by different threads and
                // there's no guarantee of the order.
                (_docs[collNss]).push_back(BSON("create" << collNss.coll()));
            } else
                FAIL("Unexpected create") << " on " << collNss.toStringForErrorMsg();
        };

        _opObserver->onInsertsFn =
            [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
                std::lock_guard<std::mutex> lock(_mutex);
                if (nss == _nss || nss == NamespaceString::kSessionTransactionsTableNamespace) {
                    // Storing the inserted documents in a sorted data structure to make checking
                    // for valid results easier. The inserts will be performed by different threads
                    // and there's no guarantee of the order.
                    (_docs[nss]).insert(_docs[nss].end(), docs.begin(), docs.end());
                } else if (!nss.isOplog()) {  // Allow insertion of documents into the oplog via
                                              // insertDocument for some tests in this file
                    FAIL("Unexpected insert")
                        << " into " << nss.toStringForErrorMsg() << " first doc: " << docs.front();
                }
            };

        _workerPool = makeReplWorkerPool();
    }

    void tearDown() override {
        OplogApplierImplTest::tearDown();
    }

protected:
    TenantId _tenantId;
    NamespaceString _nss;
    NamespaceString _cmdNss;
    boost::optional<UUID> _uuid;
    LogicalSessionId _lsid;
    TxnNumber _txnNum;
    boost::optional<OplogEntry> _commitOp;
    std::map<NamespaceString, std::vector<BSONObj>> _docs;
    std::unique_ptr<ThreadPool> _workerPool;

private:
    std::mutex _mutex;
};

TEST_F(MultiOplogEntryOplogApplierImplTestMultitenant,
       MultiApplyUnpreparedTransactionTwoBatchesFeatureFlagOn) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", true);
    // Tests an unprepared transaction with ops both in the batch with the commit and prior batches.
    // Populate transaction with 2 linked entries - a create collection and an insert.
    std::vector<OplogEntry> ops;
    ops.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 1), 1LL},
        _cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "c"
                                                << "tid" << _tenantId << "ns" << _nss.ns_forTest()
                                                << "ui" << *_uuid << "o"
                                                << BSON("create" << _nss.coll())))
                        << "partialTxn" << true),
        _lsid,
        _txnNum,
        {StmtId(0)},
        OpTime()));

    ops.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 2), 1LL},
        _cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "tid" << _tenantId << "ns" << _nss.ns_forTest()
                                                << "ui" << *_uuid << "o" << BSON("_id" << 1)))
                        << "partialTxn" << true),
        _lsid,
        _txnNum,
        {StmtId(1)},
        ops.back().getOpTime()));

    auto commitOp = makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 3), 1LL},
                                                                   _cmdNss,
                                                                   BSON("applyOps" << BSONArray()),
                                                                   _lsid,
                                                                   _txnNum,
                                                                   {StmtId(2)},
                                                                   ops.back().getOpTime());

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Insert the first entry in its own batch.  This should result in the oplog entry being written
    // but the entry should not be applied as it is part of a pending transaction.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {ops[0]}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_EQ(0U, _docs[_nss].size());

    // Insert the rest of the entries, including the commit.  These entries should be added to the
    // oplog, and all the entries including the first should be applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {ops[1], commitOp}));
    ASSERT_EQ(3U, getOplogSize());
    ASSERT_EQ(2U, _docs[_nss].size());

    // Check that we applied the expected documents
    auto nssIt = _docs[_nss].begin();
    ASSERT_BSONOBJ_EQ(BSON("create" << _nss.coll()), *nssIt);
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *(++nssIt));
}

TEST_F(MultiOplogEntryOplogApplierImplTestMultitenant,
       MultiApplyUnpreparedTransactionTwoBatchesFeatureFlagOff) {
    setServerParameter("multitenancySupport", true);
    setServerParameter("featureFlagRequireTenantID", false);
    // Tests an unprepared transaction with ops both in the batch with the commit and prior batches.
    // Populate transaction with 2 linked entries - a create collection and an insert.
    std::vector<OplogEntry> ops;
    ops.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 1), 1LL},
        _cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "c"
                                                << "ns" << _nss.toStringWithTenantId_forTest()
                                                << "ui" << *_uuid << "o"
                                                << BSON("create" << _nss.coll())))
                        << "partialTxn" << true),
        _lsid,
        _txnNum,
        {StmtId(0)},
        OpTime()));

    ops.push_back(makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 2), 1LL},
        _cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << _nss.toStringWithTenantId_forTest()
                                                << "ui" << *_uuid << "o" << BSON("_id" << 1)))
                        << "partialTxn" << true),
        _lsid,
        _txnNum,
        {StmtId(1)},
        ops.back().getOpTime()));

    auto commitOp = makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 3), 1LL},
                                                                   _cmdNss,
                                                                   BSON("applyOps" << BSONArray()),
                                                                   _lsid,
                                                                   _txnNum,
                                                                   {StmtId(2)},
                                                                   ops.back().getOpTime());

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Insert the first entry in its own batch.  This should result in the oplog entry being written
    // but the entry should not be applied as it is part of a pending transaction.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {ops[0]}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_EQ(0U, _docs[_nss].size());

    // Insert the rest of the entries, including the commit.  These entries should be added to the
    // oplog, and all the entries including the first should be applied.
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {ops[1], commitOp}));
    ASSERT_EQ(3U, getOplogSize());
    ASSERT_EQ(2U, _docs[_nss].size());

    // Check that we applied the expected documents
    auto nssIt = _docs[_nss].begin();
    ASSERT_BSONOBJ_EQ(BSON("create" << _nss.coll()), *nssIt);
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *(++nssIt));
}

class MultiOplogEntryPreparedTransactionTest : public MultiOplogEntryOplogApplierImplTest {
protected:
    void setUp() override {
        MultiOplogEntryOplogApplierImplTest::setUp();

        _prepareWithPrevOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 3), 1LL},
            _nss1,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss2.ns_forTest() << "ui" << *_uuid2
                                                    << "o" << BSON("_id" << 3)))
                            << "prepare" << true),
            _lsid,
            _txnNum,
            {StmtId(2)},
            _insertOp2->getOpTime());
        _prepareWithPrevOpAndStartOpTime = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 3), 1LL},
            _nss1,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss2.ns_forTest() << "ui" << *_uuid2
                                                    << "o" << BSON("_id" << 3)))
                            << "prepare" << true << "startOpTime"
                            << _insertOp1->getOpTime().toBSON()),
            _lsid,
            _txnNum,
            {StmtId(2)},
            _insertOp2->getOpTime());
        _singlePrepareApplyOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 3), 1LL},
            _nss1,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                    << "o" << BSON("_id" << 0)))
                            << "prepare" << true),
            _lsid,
            _txnNum,
            {StmtId(0)},
            OpTime());
        _commitPrepareWithPrevOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 4), 1LL},
            _nss1,
            BSON("commitTransaction" << 1 << "commitTimestamp" << Timestamp(Seconds(1), 4)),
            _lsid,
            _txnNum,
            {StmtId(3)},
            _prepareWithPrevOp->getOpTime());
        _commitSinglePrepareApplyOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(1), 4), 1LL},
            _nss1,
            BSON("commitTransaction" << 1 << "commitTimestamp" << Timestamp(Seconds(1), 4)),
            _lsid,
            _txnNum,
            {StmtId(1)},
            _singlePrepareApplyOp->getOpTime());
        _abortPrepareWithPrevOp =
            makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 4), 1LL},
                                                           _nss1,
                                                           BSON("abortTransaction" << 1),
                                                           _lsid,
                                                           _txnNum,
                                                           {StmtId(3)},
                                                           _prepareWithPrevOp->getOpTime());
        _abortSinglePrepareApplyOp = _abortPrepareWithPrevOp =
            makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(1), 4), 1LL},
                                                           _nss1,
                                                           BSON("abortTransaction" << 1),
                                                           _lsid,
                                                           _txnNum,
                                                           {StmtId(1)},
                                                           _singlePrepareApplyOp->getOpTime());
    }

protected:
    boost::optional<OplogEntry> _commitPrepareWithPrevOp, _abortPrepareWithPrevOp,
        _singlePrepareApplyOp, _prepareWithPrevOp, _prepareWithPrevOpAndStartOpTime,
        _commitSinglePrepareApplyOp, _abortSinglePrepareApplyOp;

private:
    std::mutex _insertMutex;
};

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplyPreparedTransactionSteadyState) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Apply a batch with the insert operations.  This should result in the oplog entries being put
    // in the oplog and updating the transaction table, but not actually being applied because they
    // are part of a pending transaction.
    getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), _insertOp2->getTimestamp(), true);
    const auto expectedStartOpTime = _insertOp1->getOpTime();
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1, *_insertOp2}));
    ASSERT_EQ(2U, getOplogSize());
    ASSERT_BSONOBJ_EQ(_insertOp1->getEntry().toBSON(), getFirstOplogDoc());
    ASSERT_BSONOBJ_EQ(_insertOp2->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _insertOp1->getOpTime(),
                  _insertOp1->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Apply a batch with only the prepare.  This should result in the prepare being put in the
    // oplog, and the two previous entries being applied (but in a transaction) along with the
    // nested insert in the prepare oplog entry.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_prepareWithPrevOp}));
    ASSERT_EQ(3U, getOplogSize());
    ASSERT_BSONOBJ_EQ(_prepareWithPrevOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOp->getOpTime(),
                  _prepareWithPrevOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the commit being put in the oplog,
    // and the three previous entries being committed.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitPrepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitPrepareWithPrevOp}));
    ASSERT_BSONOBJ_EQ(_commitPrepareWithPrevOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitPrepareWithPrevOp->getOpTime(),
                  _commitPrepareWithPrevOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplyAbortPreparedTransactionCheckTxnTable) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Apply a batch with the insert operations.  This should result in the oplog entries being put
    // in the oplog and updating the transaction table, but not actually being applied because they
    // are part of a pending transaction.
    getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), _insertOp1->getTimestamp(), true);
    const auto expectedStartOpTime = _insertOp1->getOpTime();
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1, *_insertOp2}));
    checkTxnTable(_lsid,
                  _txnNum,
                  _insertOp1->getOpTime(),
                  _insertOp1->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Apply a batch with only the prepare.  This should result in the prepare being put in the
    // oplog, and the two previous entries being applied (but in a transaction) along with the
    // nested insert in the prepare oplog entry.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_prepareWithPrevOp}));
    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOp->getOpTime(),
                  _prepareWithPrevOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the abort.  This should result in the abort being put in the
    // oplog and the transaction table being updated accordingly.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _abortPrepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_abortPrepareWithPrevOp}));
    ASSERT_BSONOBJ_EQ(_abortPrepareWithPrevOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _abortPrepareWithPrevOp->getOpTime(),
                  _abortPrepareWithPrevOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kAborted);
}

class MultiOplogEntryPreparedTransactionRollbackTimestampTest
    : public MultiOplogEntryPreparedTransactionTest {
protected:
    struct RollbackTimestampCounts {
        size_t preparedSessions;
        size_t timestampedRollbacks;
    };

    RollbackTimestampCounts applyAbortAndCountRollbackTimestampLogs(
        std::vector<OplogEntry> preparePrefix,
        const OplogEntry& prepareOp,
        const OplogEntry& abortOp) {
        NoopOplogApplierObserver observer;
        OplogApplierImpl oplogApplier(
            nullptr,
            nullptr,
            &observer,
            ReplicationCoordinator::get(_opCtx.get()),
            getConsistencyMarkers(),
            getStorageInterface(),
            repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
            _workerPool.get());

        if (!preparePrefix.empty()) {
            getStorageInterface()->oplogDiskLocRegister(
                _opCtx.get(), preparePrefix.back().getTimestamp(), true);
            ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), std::move(preparePrefix)));
        }

        // Apply prepare
        getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), prepareOp.getTimestamp(), true);
        ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {prepareOp}));

        // Count the number of WT txn sessions the prepared txn splits into
        const auto splitSessions = ReplicationCoordinator::get(_opCtx.get())
                                       ->getSplitPrepareSessionManager()
                                       ->getSplitSessions_forTest(_lsid, _txnNum);
        const size_t preparedSessions = (splitSessions ? splitSessions->size() : 0) + 1;

        // Need verbosity level 3 to capture the rollbackTimestamp
        unittest::MinimumLoggedSeverityGuard verbosityGuard{logv2::LogComponent::kStorage,
                                                            logv2::LogSeverity::Debug(3)};
        // Apply abort
        unittest::LogCaptureGuard logs;
        getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), abortOp.getTimestamp(), true);
        ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {abortOp}));
        logs.stop();

        checkTxnTable(_lsid,
                      _txnNum,
                      abortOp.getOpTime(),
                      abortOp.getWallClockTime(),
                      boost::none,
                      DurableTxnStateEnum::kAborted);

        // Return count of log messages containing the abort's rollbackTimestamp
        return {
            preparedSessions,
            logs.countBSONContainingSubset(BSON(
                "id" << 22413 << "attr" << BSON("rollbackTimestamp" << abortOp.getTimestamp())))};
    }
};

TEST_F(MultiOplogEntryPreparedTransactionRollbackTimestampTest,
       AbortOfSingleEntryPreparedTransactionSetsRollbackTimestamp) {
    unittest::ServerParameterGuard flag{"featureFlagPreparedTransactionsPreciseCheckpoints", true};
    const auto counts = applyAbortAndCountRollbackTimestampLogs(
        {}, *_singlePrepareApplyOp, *_abortSinglePrepareApplyOp);
    ASSERT_EQ(counts.preparedSessions, counts.timestampedRollbacks);
}

TEST_F(MultiOplogEntryPreparedTransactionRollbackTimestampTest,
       AbortOfPreparedTransactionDoesNotSetRollbackTimestampWithoutFeatureFlag) {
    unittest::ServerParameterGuard flag{"featureFlagPreparedTransactionsPreciseCheckpoints", false};
    ASSERT_EQ(0U,
              applyAbortAndCountRollbackTimestampLogs(
                  {}, *_singlePrepareApplyOp, *_abortSinglePrepareApplyOp)
                  .timestampedRollbacks);
}

TEST_F(MultiOplogEntryPreparedTransactionRollbackTimestampTest,
       AbortOfMultiEntryPreparedTransactionSetsRollbackTimestamp) {
    unittest::ServerParameterGuard flag{"featureFlagPreparedTransactionsPreciseCheckpoints", true};
    const auto counts = applyAbortAndCountRollbackTimestampLogs(
        {*_insertOp1, *_insertOp2}, *_prepareWithPrevOp, *_abortPrepareWithPrevOp);
    ASSERT_EQ(counts.preparedSessions, counts.timestampedRollbacks);
}

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplyPreparedTransactionInitialSync) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kInitialSync),
        _workerPool.get());
    // Apply a batch with the insert operations.  This should result in the oplog entries being put
    // in the oplog and updating the transaction table, but not actually being applied because they
    // are part of a pending transaction.
    getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), _insertOp1->getTimestamp(), true);
    const auto expectedStartOpTime = _insertOp1->getOpTime();
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1, *_insertOp2}));
    ASSERT_EQ(2U, getOplogSize());
    ASSERT_BSONOBJ_EQ(_insertOp1->getEntry().toBSON(), getFirstOplogDoc());
    ASSERT_BSONOBJ_EQ(_insertOp2->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _insertOp1->getOpTime(),
                  _insertOp1->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Apply a batch with only the prepare applyOps. This should result in the prepare being put in
    // the oplog, but, since this is initial sync, nothing else.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_prepareWithPrevOp}));
    ASSERT_EQ(3U, getOplogSize());
    ASSERT_BSONOBJ_EQ(_prepareWithPrevOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOp->getOpTime(),
                  _prepareWithPrevOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the commit being put in the oplog,
    // and the three previous entries being applied.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitPrepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitPrepareWithPrevOp}));
    ASSERT_BSONOBJ_EQ(_commitPrepareWithPrevOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitPrepareWithPrevOp->getOpTime(),
                  _commitPrepareWithPrevOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

// The prepare entry carries the optime of the transaction's first applyOps entry, so the
// 'config.transactions' entry gets its 'startOpTime' even when the earlier entries are never
// applied, e.g. when initial sync starts applying after them.
TEST_F(MultiOplogEntryPreparedTransactionTest,
       MultiApplyPreparedTransactionInitialSyncWithoutEarlierEntries) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kInitialSync),
        _workerPool.get());

    // Apply a batch with only the prepare. No entry for the transaction exists beforehand.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOpAndStartOpTime->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_prepareWithPrevOpAndStartOpTime}));
    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOpAndStartOpTime->getOpTime(),
                  _prepareWithPrevOpAndStartOpTime->getWallClockTime(),
                  _insertOp1->getOpTime(),
                  DurableTxnStateEnum::kPrepared);
}

// When the earlier entries are applied, the 'config.transactions' entry is the same whether or not
// the prepare entry carries 'startOpTime'.
TEST_F(MultiOplogEntryPreparedTransactionTest,
       MultiApplyPreparedTransactionWithStartOpTimeMatchesWithout) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), _insertOp2->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1, *_insertOp2}));
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOpAndStartOpTime->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_prepareWithPrevOpAndStartOpTime}));

    // Same expectations as for '_prepareWithPrevOp' in MultiApplyPreparedTransactionSteadyState.
    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOpAndStartOpTime->getOpTime(),
                  _prepareWithPrevOpAndStartOpTime->getWallClockTime(),
                  _insertOp1->getOpTime(),
                  DurableTxnStateEnum::kPrepared);

    // Commit, so the prepared transaction doesn't outlive the test.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitPrepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitPrepareWithPrevOp}));
}

TEST_F(MultiOplogEntryPreparedTransactionTest,
       MultiApplyPreparedTransactionWithStartOpTimeInSameBatch) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // The first entry of the transaction is in the same batch as the prepare.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOpAndStartOpTime->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(
        _opCtx.get(), {*_insertOp1, *_insertOp2, *_prepareWithPrevOpAndStartOpTime}));

    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOpAndStartOpTime->getOpTime(),
                  _prepareWithPrevOpAndStartOpTime->getWallClockTime(),
                  _insertOp1->getOpTime(),
                  DurableTxnStateEnum::kPrepared);

    // Commit, so the prepared transaction doesn't outlive the test.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitPrepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitPrepareWithPrevOp}));
}

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplyPreparedTransactionRecovery) {
    // For recovery, the oplog must contain the operations before starting.
    for (auto&& entry :
         {*_insertOp1, *_insertOp2, *_prepareWithPrevOp, *_commitPrepareWithPrevOp}) {
        ASSERT_OK(getStorageInterface()->insertDocument(
            _opCtx.get(),
            NamespaceString::kRsOplogNamespace,
            {entry.getEntry().toBSON(), entry.getOpTime().getTimestamp()},
            entry.getOpTime().getTerm()));
    }
    // Ignore docs inserted into oplog in setup.
    auto sizeBeforeApplies = getOplogSize();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kStableRecovering),
        _workerPool.get());

    // Apply a batch with the insert operations.  This should have no effect, because this is
    // recovery.
    getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), _insertOp1->getTimestamp(), true);
    const auto expectedStartOpTime = _insertOp1->getOpTime();
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_insertOp1, *_insertOp2}));
    ASSERT_EQ(sizeBeforeApplies, getOplogSize());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _insertOp1->getOpTime(),
                  _insertOp1->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kInProgress);

    // Apply a batch with only the prepare applyOps. This should have no effect, since this is
    // recovery.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_prepareWithPrevOp}));
    ASSERT_EQ(sizeBeforeApplies, getOplogSize());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _prepareWithPrevOp->getOpTime(),
                  _prepareWithPrevOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the the three previous entries
    // being applied.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitPrepareWithPrevOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitPrepareWithPrevOp}));
    ASSERT_EQ(sizeBeforeApplies, getOplogSize());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2U, _insertedDocs[_nss2].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitPrepareWithPrevOp->getOpTime(),
                  _commitPrepareWithPrevOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplySingleApplyOpsPreparedTransaction) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());
    const auto expectedStartOpTime = _singlePrepareApplyOp->getOpTime();

    // Apply a batch with only the prepare applyOps. This should result in the prepare being put in
    // the oplog, and the nested insert being applied (but in a transaction).
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _singlePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_singlePrepareApplyOp}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_BSONOBJ_EQ(_singlePrepareApplyOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    checkTxnTable(_lsid,
                  _txnNum,
                  _singlePrepareApplyOp->getOpTime(),
                  _singlePrepareApplyOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the commit being put in
    // the oplog, and prepared insert being committed.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitSinglePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitSinglePrepareApplyOp}));
    ASSERT_BSONOBJ_EQ(_commitSinglePrepareApplyOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitSinglePrepareApplyOp->getOpTime(),
                  _commitSinglePrepareApplyOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplyEmptyApplyOpsPreparedTransaction) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    auto emptyPrepareApplyOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 3), 1LL},
        _nss1,
        BSON("applyOps" << BSONArray() << "prepare" << true),
        _lsid,
        _txnNum,
        {StmtId(0)},
        OpTime());
    const auto expectedStartOpTime = emptyPrepareApplyOp.getOpTime();

    // Apply a batch with only the prepare applyOps. This should result in the prepare being put in
    // the oplog, and the nested insert being applied (but in a transaction).
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), emptyPrepareApplyOp.getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {emptyPrepareApplyOp}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_BSONOBJ_EQ(emptyPrepareApplyOp.getEntry().toBSON(), getLastOplogDoc());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  emptyPrepareApplyOp.getOpTime(),
                  emptyPrepareApplyOp.getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the commit being put in the oplog,
    // and prepared insert being committed.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitSinglePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitSinglePrepareApplyOp}));
    ASSERT_BSONOBJ_EQ(_commitSinglePrepareApplyOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitSinglePrepareApplyOp->getOpTime(),
                  _commitSinglePrepareApplyOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryPreparedTransactionTest, MultiApplyAbortSingleApplyOpsPreparedTransaction) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    const auto expectedStartOpTime = _singlePrepareApplyOp->getOpTime();
    // Apply a batch with only the prepare applyOps. This should result in the prepare being put in
    // the oplog, and the nested insert being applied (but in a transaction).
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _singlePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_singlePrepareApplyOp}));
    checkTxnTable(_lsid,
                  _txnNum,
                  _singlePrepareApplyOp->getOpTime(),
                  _singlePrepareApplyOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the abort.  This should result in the abort being put in the
    // oplog and the transaction table being updated accordingly.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _abortSinglePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_abortSinglePrepareApplyOp}));
    ASSERT_BSONOBJ_EQ(_abortSinglePrepareApplyOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _abortSinglePrepareApplyOp->getOpTime(),
                  _abortSinglePrepareApplyOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kAborted);
}

TEST_F(MultiOplogEntryPreparedTransactionTest,
       MultiApplySingleApplyOpsPreparedTransactionInitialSync) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kInitialSync),
        _workerPool.get());

    const auto expectedStartOpTime = _singlePrepareApplyOp->getOpTime();

    // Apply a batch with only the prepare applyOps. This should result in the prepare being put in
    // the oplog, but, since this is initial sync, nothing else.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _singlePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_singlePrepareApplyOp}));
    ASSERT_EQ(1U, getOplogSize());
    ASSERT_BSONOBJ_EQ(_singlePrepareApplyOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _singlePrepareApplyOp->getOpTime(),
                  _singlePrepareApplyOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the commit being put in the oplog,
    // and the previous entry being applied.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitSinglePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitSinglePrepareApplyOp}));
    ASSERT_BSONOBJ_EQ(_commitSinglePrepareApplyOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitSinglePrepareApplyOp->getOpTime(),
                  _commitSinglePrepareApplyOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

TEST_F(MultiOplogEntryPreparedTransactionTest,
       MultiApplySingleApplyOpsPreparedTransactionRecovery) {
    // For recovery, the oplog must contain the operations before starting.
    for (auto&& entry : {*_singlePrepareApplyOp, *_commitPrepareWithPrevOp}) {
        ASSERT_OK(getStorageInterface()->insertDocument(
            _opCtx.get(),
            NamespaceString::kRsOplogNamespace,
            {entry.getEntry().toBSON(), entry.getOpTime().getTimestamp()},
            entry.getOpTime().getTerm()));
    }
    // Ignore docs inserted into oplog in setup.
    auto sizeBeforeApplies = getOplogSize();

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kStableRecovering),
        _workerPool.get());

    const auto expectedStartOpTime = _singlePrepareApplyOp->getOpTime();

    // Apply a batch with only the prepare applyOps. This should have no effect, since this is
    // recovery.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _singlePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_singlePrepareApplyOp}));
    ASSERT_EQ(sizeBeforeApplies, getOplogSize());
    ASSERT_TRUE(_insertedDocs[_nss1].empty());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _singlePrepareApplyOp->getOpTime(),
                  _singlePrepareApplyOp->getWallClockTime(),
                  expectedStartOpTime,
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit.  This should result in the previous entry being
    // applied.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitSinglePrepareApplyOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitSinglePrepareApplyOp}));
    ASSERT_EQ(sizeBeforeApplies, getOplogSize());
    ASSERT_EQ(1U, _insertedDocs[_nss1].size());
    ASSERT_TRUE(_insertedDocs[_nss2].empty());
    checkTxnTable(_lsid,
                  _txnNum,
                  _commitSinglePrepareApplyOp->getOpTime(),
                  _commitSinglePrepareApplyOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
}

class MultiPreparedTransactionsInOneBatchTest : public MultiOplogEntryOplogApplierImplTest {
protected:
    void setUp() override {
        MultiOplogEntryOplogApplierImplTest::setUp();

        const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin.$cmd");
        _lsid1 = makeLogicalSessionId(_opCtx.get());
        _lsid2 = makeLogicalSessionId(_opCtx.get());
        _txnNum1 = _txnNum2 = 1;

        _prepareWithInsertsOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(2), 1), 1LL},
            cmdNss,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                    << "o" << BSON("_id" << 1))
                                          << BSON("op" << "i"
                                                       << "ns" << _nss1.ns_forTest() << "ui"
                                                       << *_uuid1 << "o" << BSON("_id" << 2)))
                            << "prepare" << true),
            _lsid1,
            _txnNum1,
            {StmtId(0)},
            OpTime());
        _nonTxnInsertOp1 =
            makeInsertDocumentOplogEntry({Timestamp(Seconds(2), 2), 1LL}, _nss1, BSON("_id" << 3));
        _nonTxnInsertOp2 =
            makeInsertDocumentOplogEntry({Timestamp(Seconds(2), 3), 1LL}, _nss1, BSON("_id" << 4));
        _prepareWithDeletesOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(2), 4), 1LL},
            cmdNss,
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "d"
                                                    << "ns" << _nss1.ns_forTest() << "ui" << *_uuid1
                                                    << "o" << BSON("_id" << 3))
                                          << BSON("op" << "d"
                                                       << "ns" << _nss1.ns_forTest() << "ui"
                                                       << *_uuid1 << "o" << BSON("_id" << 4)))
                            << "prepare" << true),
            _lsid2,
            _txnNum2,
            {StmtId(0)},
            OpTime());
        _commitPrepareWithInsertsOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            {Timestamp(Seconds(3), 1), 1LL},
            cmdNss,
            BSON("commitTransaction" << 1 << "commitTimestamp" << Timestamp(Seconds(3), 1)),
            _lsid1,
            _txnNum1,
            {StmtId(1)},
            _prepareWithInsertsOp->getOpTime());
        _abortPrepareWithDeletesOp =
            makeCommandOplogEntryWithSessionInfoAndStmtIds({Timestamp(Seconds(3), 2), 1LL},
                                                           cmdNss,
                                                           BSON("abortTransaction" << 1),
                                                           _lsid2,
                                                           _txnNum2,
                                                           {StmtId(1)},
                                                           _prepareWithDeletesOp->getOpTime());

        _workerPool = makeReplWorkerPool(64);

        _opObserver->onDeleteFn = [&](OperationContext*,
                                      const CollectionPtr& coll,
                                      StmtId,
                                      const BSONObj&,
                                      const OplogDeleteEntryArgs& args) {
            std::lock_guard<std::mutex> lock(_deleteMutex);
            auto nss = coll->ns();
            if (nss == _nss1 || nss == _nss2 ||
                nss == NamespaceString::kSessionTransactionsTableNamespace) {
                // Storing the deleted documents in a sorted data structure to make checking for
                // valid results easier. The delete will be performed by different threads and
                // there's no guarantee of the order.
                _deletedDocs[nss]++;
            } else
                FAIL("Unexpected delete") << " from " << nss.toStringForErrorMsg();
        };
    }

protected:
    LogicalSessionId _lsid1, _lsid2;
    TxnNumber _txnNum1, _txnNum2;
    boost::optional<OplogEntry> _nonTxnInsertOp1, _nonTxnInsertOp2;
    boost::optional<OplogEntry> _prepareWithInsertsOp, _prepareWithDeletesOp;
    boost::optional<OplogEntry> _commitPrepareWithInsertsOp, _abortPrepareWithDeletesOp;
    std::map<NamespaceString, int> _deletedDocs;

private:
    std::mutex _insertMutex;
    std::mutex _deleteMutex;
};

TEST_F(MultiPreparedTransactionsInOneBatchTest, CommitAndAbortMultiPreparedTransactionsInOneBatch) {
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    // Apply a batch with multiple prepares and regular CRUD ops.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _prepareWithDeletesOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(
        _opCtx.get(),
        {*_prepareWithInsertsOp, *_nonTxnInsertOp1, *_nonTxnInsertOp2, *_prepareWithDeletesOp}));
    ASSERT_EQ(4U, getOplogSize());
    ASSERT_EQ(4U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2, _deletedDocs[_nss1]);
    checkTxnTable(_lsid1,
                  _txnNum1,
                  _prepareWithInsertsOp->getOpTime(),
                  _prepareWithInsertsOp->getWallClockTime(),
                  _prepareWithInsertsOp->getOpTime(),
                  DurableTxnStateEnum::kPrepared);
    checkTxnTable(_lsid2,
                  _txnNum2,
                  _prepareWithDeletesOp->getOpTime(),
                  _prepareWithDeletesOp->getWallClockTime(),
                  _prepareWithDeletesOp->getOpTime(),
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the commit for the first prepare.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _commitPrepareWithInsertsOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_commitPrepareWithInsertsOp}));

    ASSERT_BSONOBJ_EQ(_commitPrepareWithInsertsOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(5U, getOplogSize());
    ASSERT_EQ(4U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2, _deletedDocs[_nss1]);
    checkTxnTable(_lsid1,
                  _txnNum1,
                  _commitPrepareWithInsertsOp->getOpTime(),
                  _commitPrepareWithInsertsOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
    checkTxnTable(_lsid2,
                  _txnNum2,
                  _prepareWithDeletesOp->getOpTime(),
                  _prepareWithDeletesOp->getWallClockTime(),
                  _prepareWithDeletesOp->getOpTime(),
                  DurableTxnStateEnum::kPrepared);

    // Apply a batch with only the abort for the second prepare.
    getStorageInterface()->oplogDiskLocRegister(
        _opCtx.get(), _abortPrepareWithDeletesOp->getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {*_abortPrepareWithDeletesOp}));

    ASSERT_BSONOBJ_EQ(_abortPrepareWithDeletesOp->getEntry().toBSON(), getLastOplogDoc());
    ASSERT_EQ(6U, getOplogSize());
    ASSERT_EQ(4U, _insertedDocs[_nss1].size());
    ASSERT_EQ(2, _deletedDocs[_nss1]);
    checkTxnTable(_lsid1,
                  _txnNum1,
                  _commitPrepareWithInsertsOp->getOpTime(),
                  _commitPrepareWithInsertsOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kCommitted);
    checkTxnTable(_lsid2,
                  _txnNum2,
                  _abortPrepareWithDeletesOp->getOpTime(),
                  _abortPrepareWithDeletesOp->getWallClockTime(),
                  boost::none,
                  DurableTxnStateEnum::kAborted);
}

void testWorkerMultikeyPaths(OperationContext* opCtx,
                             const OplogEntry& op,
                             unsigned long numPaths) {
    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kSecondary, false));
    WorkerMultikeyPathInfo pathInfo;
    std::vector<ApplierOperation> ops = {ApplierOperation{&op}};
    const bool dataIsConsistent = true;
    ASSERT_OK(oplogApplier.applyOplogBatchPerWorker(opCtx, ops, pathInfo, dataIsConsistent));
    ASSERT_EQ(pathInfo.size(), numPaths);
}

void collectWorkerMultikeyPathInfo(OperationContext* opCtx,
                                   std::vector<ApplierOperation> ops,
                                   WorkerMultikeyPathInfo* pathInfo) {
    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kSecondary, false));
    const bool dataIsConsistent = true;
    ASSERT_OK(oplogApplier.applyOplogBatchPerWorker(opCtx, ops, *pathInfo, dataIsConsistent));
}

void applyOplogBatchAndCollectWorkerMultikeyPathInfo(OperationContext* opCtx,
                                                     std::vector<OplogEntry>* ops,
                                                     WorkerMultikeyPathInfo* pathInfo) {
    NoopOplogApplierObserver observer;
    auto workerPool = makeReplWorkerPool();
    OplogApplierImpl oplogApplier(nullptr,
                                  nullptr,
                                  &observer,
                                  ReplicationCoordinator::get(opCtx),
                                  nullptr,
                                  nullptr,
                                  OplogApplier::Options(OplogApplication::Mode::kSecondary, false),
                                  workerPool.get());
    std::vector<std::vector<ApplierOperation>> writerVectors(
        workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    oplogApplier.fillWriterVectors_forTest(opCtx, ops, &writerVectors, &derivedOps);

    TestApplyOplogGroupApplier workerApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kSecondary, false));
    for (auto& writer : writerVectors) {
        if (writer.empty()) {
            continue;
        }
        WorkerMultikeyPathInfo workerPathInfo;
        const bool dataIsConsistent = true;
        ASSERT_OK(workerApplier.applyOplogBatchPerWorker(
            opCtx, writer, workerPathInfo, dataIsConsistent));
        pathInfo->insert(pathInfo->end(), workerPathInfo.begin(), workerPathInfo.end());
    }
}

BSONObj makeUpdateApplyOpsEntry(const NamespaceString& nss,
                                const UUID& uuid,
                                const BSONObj& documentToUpdate,
                                const BSONObj& updatedDocument) {
    return BSON("op" << "u"
                     << "ns" << nss.toString_forTest() << "ui" << uuid << "o" << updatedDocument
                     << "o2" << documentToUpdate);
}

TEST_F(OplogApplierImplTest, StartTrackingMultikeyPathInfoDoesNotClearExistingInfo) {
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    tracker.startTrackingMultikeyPathInfo();
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 UUID::gen(),
                                 "a_1",
                                 {},
                                 MultikeyPaths{{0U}},
                                 Timestamp(Seconds(1), 0)});
    tracker.stopTrackingMultikeyPathInfo();

    tracker.startTrackingMultikeyPathInfo();
    ASSERT_EQ(1UL, tracker.getMultikeyPathInfo().size());

    tracker.stopTrackingMultikeyPathInfo();
    tracker.clear();
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerKeepsDifferentTimestampPathsSeparate) {
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    const auto uuid = UUID::gen();
    tracker.startTrackingMultikeyPathInfo();
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuid,
                                 "a_1_b_1",
                                 {},
                                 MultikeyPaths{{0U}, {}},
                                 Timestamp(Seconds(1), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuid,
                                 "a_1_b_1",
                                 {},
                                 MultikeyPaths{{}, {0U}},
                                 Timestamp(Seconds(2), 0)});

    ASSERT_EQ(2UL, tracker.getMultikeyPathInfo().size());
    ASSERT_EQ(MultikeyPaths({{0U}, {}}), tracker.getMultikeyPathInfo()[0].multikeyPaths);
    ASSERT_EQ(MultikeyPaths({{}, {0U}}), tracker.getMultikeyPathInfo()[1].multikeyPaths);

    tracker.stopTrackingMultikeyPathInfo();
    tracker.clear();
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerEquivalentEntriesCollapseRegardlessOfOrder) {
    // Three entries with the same index, collection, and timestamp pushed in arbitrary order with
    // different sub-paths must collapse into a single tracker entry whose paths are the union.
    const auto uuid = UUID::gen();
    const auto ts = Timestamp(Seconds(1), 0);
    const std::vector<MultikeyPathInfo> entries = {
        {makeNamespace("tracker"), uuid, "a_1_b_1", {}, MultikeyPaths{{0U}, {}}, ts},
        {makeNamespace("tracker"), uuid, "a_1_b_1", {}, MultikeyPaths{{}, {0U}}, ts},
        {makeNamespace("tracker"), uuid, "a_1_b_1", {}, MultikeyPaths{{0U}, {0U}}, ts},
    };

    auto buildPathInfoAndHistory = [&](const std::vector<size_t>& order) {
        MultikeyPathTracker tracker;
        tracker.startTrackingMultikeyPathInfo();
        for (const auto idx : order) {
            tracker.addMultikeyPathInfo(MultikeyPathInfo(entries[idx]));
        }

        return std::make_pair(tracker.getMultikeyPathInfo(), tracker.sortByTimestamp());
    };

    // Every ordering of the equivalent entries must collapse into the same single tracker entry
    // and the same single-element timestamp history.
    std::vector<size_t> order(entries.size());
    std::iota(order.begin(), order.end(), 0);
    do {
        auto [pathInfo, history] = buildPathInfoAndHistory(order);

        ASSERT_EQ(1UL, pathInfo.size());
        ASSERT_EQ(MultikeyPaths({{0U}, {0U}}), pathInfo[0].multikeyPaths);
        ASSERT_EQ(1UL, history.size());
        ASSERT_EQ(ts, history[0].earliestTimestamp);
        ASSERT_EQ(MultikeyPaths({{0U}, {0U}}), history[0].multikeyPaths);
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerHistoryHandlesMultipleIndicesIndependently) {
    // Two indices interleaved across timestamps must be sorted without merging changes from
    // different timestamps or indices.
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    const auto uuidA = UUID::gen();
    const auto uuidB = UUID::gen();
    tracker.startTrackingMultikeyPathInfo();
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuidA,
                                 "a_1_b_1",
                                 {},
                                 MultikeyPaths{{0U}, {}},
                                 Timestamp(Seconds(1), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuidB,
                                 "c_1",
                                 {},
                                 MultikeyPaths{{0U}},
                                 Timestamp(Seconds(2), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuidA,
                                 "a_1_b_1",
                                 {},
                                 MultikeyPaths{{}, {0U}},
                                 Timestamp(Seconds(3), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuidB,
                                 "c_1",
                                 {},
                                 MultikeyPaths{{1U}},
                                 Timestamp(Seconds(4), 0)});

    auto history = tracker.sortByTimestamp();
    ASSERT_EQ(4UL, history.size());

    ASSERT_EQ(Timestamp(Seconds(1), 0), history[0].earliestTimestamp);
    ASSERT_EQ(uuidA, history[0].collectionUUID);
    ASSERT_EQ(MultikeyPaths({{0U}, {}}), history[0].multikeyPaths);

    ASSERT_EQ(Timestamp(Seconds(2), 0), history[1].earliestTimestamp);
    ASSERT_EQ(uuidB, history[1].collectionUUID);
    ASSERT_EQ(MultikeyPaths({{0U}}), history[1].multikeyPaths);

    ASSERT_EQ(Timestamp(Seconds(3), 0), history[2].earliestTimestamp);
    ASSERT_EQ(uuidA, history[2].collectionUUID);
    ASSERT_EQ(MultikeyPaths({{}, {0U}}), history[2].multikeyPaths);

    ASSERT_EQ(Timestamp(Seconds(4), 0), history[3].earliestTimestamp);
    ASSERT_EQ(uuidB, history[3].collectionUUID);
    ASSERT_EQ(MultikeyPaths({{1U}}), history[3].multikeyPaths);

    tracker.stopTrackingMultikeyPathInfo();
    tracker.clear();
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerHistoryDoesNotAccumulateAcrossManyTimestamps) {
    // Ten distinct timestamps for the same compound index, each adding a new component to one of
    // the two fields. The history at Tk must contain only the delta observed at Tk. Catalog writes
    // later merge these deltas into the current durable metadata state.
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    const auto uuid = UUID::gen();
    tracker.startTrackingMultikeyPathInfo();
    constexpr int kNumEntries = 10;
    for (int i = 1; i <= kNumEntries; ++i) {
        MultikeyPaths paths(2);
        paths[!(i % 2)].insert(static_cast<size_t>(i));
        tracker.addMultikeyPathInfo(
            {makeNamespace("tracker"), uuid, "a_1_b_1", {}, paths, Timestamp(Seconds(i), 0)});
    }

    auto history = tracker.sortByTimestamp();
    ASSERT_EQ(static_cast<size_t>(kNumEntries), history.size());

    for (int i = 1; i <= kNumEntries; ++i) {
        MultikeyPaths expected(2);
        expected[!(i % 2)].insert(static_cast<size_t>(i));
        ASSERT_EQ(Timestamp(Seconds(i), 0), history[i - 1].earliestTimestamp)
            << "at index " << (i - 1);
        ASSERT_EQ(expected, history[i - 1].multikeyPaths) << "at index " << (i - 1);
    }

    tracker.stopTrackingMultikeyPathInfo();
    tracker.clear();
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerKeepsWildcardMetadataKeysDeltaByTimestamp) {
    auto makeMetadataKeys = [](std::initializer_list<int> values) {
        KeyStringSet keys;
        for (const auto value : values) {
            key_string::HeapBuilder builder(
                key_string::Version::V1, BSON("" << value), key_string::ALL_ASCENDING);
            keys.insert(builder.release());
        }
        return keys;
    };

    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    const auto uuid = UUID::gen();
    tracker.startTrackingMultikeyPathInfo();

    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuid,
                                 "$**_1",
                                 makeMetadataKeys({1, 2}),
                                 {},
                                 Timestamp(Seconds(1), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuid,
                                 "$**_1",
                                 makeMetadataKeys({3}),
                                 {},
                                 Timestamp(Seconds(1), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuid,
                                 "$**_1",
                                 makeMetadataKeys({4, 5}),
                                 {},
                                 Timestamp(Seconds(2), 0)});

    auto history = tracker.sortByTimestamp();
    ASSERT_EQ(2UL, history.size());

    ASSERT_EQ(Timestamp(Seconds(1), 0), history[0].earliestTimestamp);
    ASSERT_EQ(makeMetadataKeys({1, 2, 3}), history[0].multikeyMetadataKeys);

    ASSERT_EQ(Timestamp(Seconds(2), 0), history[1].earliestTimestamp);
    ASSERT_EQ(makeMetadataKeys({4, 5}), history[1].multikeyMetadataKeys);

    tracker.stopTrackingMultikeyPathInfo();
    tracker.clear();
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerHistoryIsIndependentOfInsertionOrder) {
    // The same set of entries inserted in two different orders (forward and shuffled) must
    // produce the exact same history.
    const auto uuid = UUID::gen();
    auto buildHistory = [&](const std::vector<int>& order) {
        MultikeyPathTracker tracker;
        tracker.startTrackingMultikeyPathInfo();
        for (int i : order) {
            MultikeyPaths paths(2);
            paths[i % 2].insert(static_cast<size_t>(i));
            tracker.addMultikeyPathInfo(
                {makeNamespace("tracker"), uuid, "a_1_b_1", {}, paths, Timestamp(Seconds(i), 0)});
        }
        return tracker.sortByTimestamp();
    };

    auto forward = buildHistory({1, 2, 3, 4, 5});
    auto shuffled = buildHistory({3, 1, 5, 2, 4});

    ASSERT_EQ(forward.size(), shuffled.size());
    for (size_t i = 0; i < forward.size(); ++i) {
        ASSERT_EQ(forward[i].earliestTimestamp, shuffled[i].earliestTimestamp) << "at index " << i;
        ASSERT_EQ(forward[i].multikeyPaths, shuffled[i].multikeyPaths) << "at index " << i;
    }
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerHistoryTreatsDifferentUUIDsAsDifferentIndices) {
    // Two entries with the same index name but different collection UUIDs (e.g. drop+recreate)
    // must be tracked as independent histories.
    auto& tracker = MultikeyPathTracker::get(_opCtx.get());
    const auto uuidOld = UUID::gen();
    const auto uuidNew = UUID::gen();
    tracker.startTrackingMultikeyPathInfo();
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuidOld,
                                 "a_1",
                                 {},
                                 MultikeyPaths{{0U}},
                                 Timestamp(Seconds(1), 0)});
    tracker.addMultikeyPathInfo({makeNamespace("tracker"),
                                 uuidNew,
                                 "a_1",
                                 {},
                                 MultikeyPaths{{1U}},
                                 Timestamp(Seconds(2), 0)});

    auto history = tracker.sortByTimestamp();
    ASSERT_EQ(2UL, history.size());
    ASSERT_EQ(uuidOld, history[0].collectionUUID);
    ASSERT_EQ(MultikeyPaths({{0U}}), history[0].multikeyPaths);
    ASSERT_EQ(uuidNew, history[1].collectionUUID);
    ASSERT_EQ(MultikeyPaths({{1U}}), history[1].multikeyPaths);

    tracker.stopTrackingMultikeyPathInfo();
    tracker.clear();
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerHistoryIsEmptyWhenTrackerIsEmpty) {
    MultikeyPathTracker tracker;
    ASSERT_TRUE(tracker.sortByTimestamp().empty());
}

TEST_F(OplogApplierImplTest, MultikeyPathTrackerHistoryAcrossMultipleWorkers) {
    // Mirrors the real applier flow: multiple worker trackers each contribute a subset of entries,
    // they get merged into one tracker, and the final history is the same as if all entries had
    // gone into a single tracker in timestamp order.
    const auto uuid = UUID::gen();

    MultikeyPathTracker workerOne;
    workerOne.startTrackingMultikeyPathInfo();
    workerOne.addMultikeyPathInfo({makeNamespace("tracker"),
                                   uuid,
                                   "a_1_b_1",
                                   {},
                                   MultikeyPaths{{0U}, {}},
                                   Timestamp(Seconds(1), 0)});
    workerOne.addMultikeyPathInfo({makeNamespace("tracker"),
                                   uuid,
                                   "a_1_b_1",
                                   {},
                                   MultikeyPaths{{}, {0U}},
                                   Timestamp(Seconds(3), 0)});

    MultikeyPathTracker workerTwo;
    workerTwo.startTrackingMultikeyPathInfo();
    workerTwo.addMultikeyPathInfo({makeNamespace("tracker"),
                                   uuid,
                                   "a_1_b_1",
                                   {},
                                   MultikeyPaths{{1U}, {}},
                                   Timestamp(Seconds(2), 0)});

    MultikeyPathTracker merged;
    merged.startTrackingMultikeyPathInfo();
    for (MultikeyPathInfo info : workerOne.getMultikeyPathInfo()) {
        merged.addMultikeyPathInfo(std::move(info));
    }
    for (MultikeyPathInfo info : workerTwo.getMultikeyPathInfo()) {
        merged.addMultikeyPathInfo(std::move(info));
    }

    auto history = merged.sortByTimestamp();
    ASSERT_EQ(3UL, history.size());
    ASSERT_EQ(Timestamp(Seconds(1), 0), history[0].earliestTimestamp);
    ASSERT_EQ(MultikeyPaths({{0U}, {}}), history[0].multikeyPaths);
    ASSERT_EQ(Timestamp(Seconds(2), 0), history[1].earliestTimestamp);
    ASSERT_EQ(MultikeyPaths({{1U}, {}}), history[1].multikeyPaths);
    ASSERT_EQ(Timestamp(Seconds(3), 0), history[2].earliestTimestamp);
    ASSERT_EQ(MultikeyPaths({{}, {0U}}), history[2].multikeyPaths);
}

TEST_F(OplogApplierImplTest, OplogApplicationThreadFuncAddsWorkerMultikeyPathInfoOnInsert) {
    // Set the state as secondary as we are going to apply createIndexes oplog entry.
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));

    NamespaceString nss = makeNamespace("test");

    {
        auto op = makeCreateCollectionOplogEntry(
            _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
    {
        auto keyPattern = BSON("a" << 1);
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(2), 0), 1LL}, nss, "a_1", keyPattern, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
    {
        auto doc = BSON("_id" << 1 << "a" << BSON_ARRAY(4 << 5));
        auto op = makeInsertDocumentOplogEntry({Timestamp(Seconds(3), 0), 1LL}, nss, doc);
        WorkerMultikeyPathInfo pathInfo;
        collectWorkerMultikeyPathInfo(_opCtx.get(), {ApplierOperation{&op}}, &pathInfo);
        ASSERT_EQ(1UL, pathInfo.size());
        ASSERT_EQ(Timestamp(Seconds(3), 0), pathInfo[0].earliestTimestamp);
    }
}

TEST_F(OplogApplierImplTest, OplogApplicationThreadFuncUsesTriggeringTimestampForGroupedInserts) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));

    NamespaceString nss = makeNamespace("test");

    {
        auto op = makeCreateCollectionOplogEntry(
            _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
    {
        auto keyPattern = BSON("a" << 1);
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(2), 0), 1LL}, nss, "a_1", keyPattern, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    auto scalarTimeInsert = Timestamp(Seconds(3), 0);
    auto multikeyTimeInsert = Timestamp(Seconds(4), 0);
    auto scalarInsert =
        makeInsertDocumentOplogEntry({scalarTimeInsert, 1LL}, nss, BSON("_id" << 1 << "a" << 1));
    auto multikeyInsert = makeInsertDocumentOplogEntry(
        {multikeyTimeInsert, 1LL}, nss, BSON("_id" << 2 << "a" << BSON_ARRAY(4 << 5)));

    std::vector<ApplierOperation> ops = {ApplierOperation{&scalarInsert},
                                         ApplierOperation{&multikeyInsert}};
    OplogEntryOrGroupedInserts groupedInserts(ops.begin(), ops.end());
    ASSERT_TRUE(groupedInserts.isGroupedInserts());

    WorkerMultikeyPathInfo pathInfo;
    auto& multikeyPathTracker = MultikeyPathTracker::get(_opCtx.get());
    {
        ON_BLOCK_EXIT(
            [&multikeyPathTracker] { multikeyPathTracker.stopTrackingMultikeyPathInfo(); });
        multikeyPathTracker.startTrackingMultikeyPathInfo();
        ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
            _opCtx.get(), groupedInserts, OplogApplication::Mode::kSecondary));
    }
    ASSERT_FALSE(multikeyPathTracker.isTrackingMultikeyPathInfo());
    pathInfo = multikeyPathTracker.getMultikeyPathInfo();
    multikeyPathTracker.clear();

    ASSERT_EQ(1UL, pathInfo.size());
    ASSERT_EQ("a_1", pathInfo[0].indexName);
    ASSERT_EQ(multikeyTimeInsert, pathInfo[0].earliestTimestamp);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncUsesPrepareOpTimestampForApplyOpsMultikeyUpdate) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));

    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    const NamespaceString nss = makeNamespace("prepared_txn_update");
    const auto uuid = UUID::gen();

    {
        auto op = makeCreateCollectionOplogEntry(
            _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, uuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
    {
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(2), 0), 1LL}, nss, "a_1", BSON("a" << 1), uuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
    {
        auto op = makeInsertDocumentOplogEntry(
            {Timestamp(Seconds(3), 0), 1LL}, nss, BSON("_id" << 1 << "a" << 1));
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    const auto lsid = makeLogicalSessionId(_opCtx.get());
    const TxnNumber txnNum(0);
    auto prepareOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(4), 0), 1LL},
        nss,
        BSON("applyOps"
             << BSON_ARRAY(makeUpdateApplyOpsEntry(
                    nss, uuid, BSON("_id" << 1), BSON("_id" << 1 << "a" << BSON_ARRAY(4 << 5))))
             << "prepare" << true),
        lsid,
        txnNum,
        {StmtId(0)},
        OpTime());

    WorkerMultikeyPathInfo pathInfo;
    std::vector<OplogEntry> prepareOps{prepareOp};
    applyOplogBatchAndCollectWorkerMultikeyPathInfo(_opCtx.get(), &prepareOps, &pathInfo);

    ASSERT_EQ(1UL, pathInfo.size());
    ASSERT_EQ("a_1", pathInfo[0].indexName);
    ASSERT(pathInfo[0].earliestTimestamp.isNull());

    auto commitOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(5), 0), 1LL},
        nss,
        BSON("commitTransaction" << 1 << "commitTimestamp" << prepareOp.getTimestamp()),
        lsid,
        txnNum,
        {StmtId(1)},
        prepareOp.getOpTime());
    WorkerMultikeyPathInfo commitPathInfo;
    std::vector<OplogEntry> commitOps{commitOp};
    applyOplogBatchAndCollectWorkerMultikeyPathInfo(_opCtx.get(), &commitOps, &commitPathInfo);
    ASSERT_TRUE(commitPathInfo.empty());
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncUsesPrepareOpTimestampForApplyOpsMultikeyInsert) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));

    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    const NamespaceString nss = makeNamespace("prepared_txn_insert");
    const auto uuid = UUID::gen();

    {
        auto op = makeCreateCollectionOplogEntry(
            _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, uuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
    {
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(2), 0), 1LL}, nss, "a_1", BSON("a" << 1), uuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    const auto lsid = makeLogicalSessionId(_opCtx.get());
    const TxnNumber txnNum(0);
    auto prepareOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(3), 0), 1LL},
        nss,
        BSON("applyOps" << BSON_ARRAY(makeInsertApplyOpsEntry(
                               nss, uuid, BSON("_id" << 1 << "a" << BSON_ARRAY(4 << 5))))
                        << "prepare" << true),
        lsid,
        txnNum,
        {StmtId(0)},
        OpTime());

    WorkerMultikeyPathInfo pathInfo;
    std::vector<OplogEntry> prepareOps{prepareOp};
    applyOplogBatchAndCollectWorkerMultikeyPathInfo(_opCtx.get(), &prepareOps, &pathInfo);

    ASSERT_EQ(1UL, pathInfo.size());
    ASSERT_EQ("a_1", pathInfo[0].indexName);
    ASSERT(pathInfo[0].earliestTimestamp.isNull());

    auto commitOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(4), 0), 1LL},
        nss,
        BSON("commitTransaction" << 1 << "commitTimestamp" << prepareOp.getTimestamp()),
        lsid,
        txnNum,
        {StmtId(1)},
        prepareOp.getOpTime());
    WorkerMultikeyPathInfo commitPathInfo;
    std::vector<OplogEntry> commitOps{commitOp};
    applyOplogBatchAndCollectWorkerMultikeyPathInfo(_opCtx.get(), &commitOps, &commitPathInfo);
    ASSERT_TRUE(commitPathInfo.empty());
}

TEST_F(OplogApplierImplTest, OplogApplicationThreadFuncAddsMultipleWorkerMultikeyPathInfo) {
    // Set the state as secondary as we are going to apply createIndexes oplog entry.
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));

    NamespaceString nss = makeNamespace("test");

    {
        auto op = makeCreateCollectionOplogEntry(
            _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    {
        auto keyPattern = BSON("a" << 1);
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(2), 0), 1LL}, nss, "a_1", keyPattern, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    {
        auto keyPattern = BSON("b" << 1);
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(3), 0), 1LL}, nss, "b_1", keyPattern, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    {
        auto seedDocA = makeInsertDocumentOplogEntry(
            {Timestamp(Seconds(4), 0), 1LL}, nss, BSON("_id" << 1 << "a" << 1));
        auto seedDocB = makeInsertDocumentOplogEntry(
            {Timestamp(Seconds(5), 0), 1LL}, nss, BSON("_id" << 2 << "b" << 1));
        auto opA = makeUpdateDocumentOplogEntry({Timestamp(Seconds(6), 0), 1LL},
                                                nss,
                                                BSON("_id" << 1),
                                                BSON("_id" << 1 << "a" << BSON_ARRAY(4 << 5)));
        auto opB = makeUpdateDocumentOplogEntry({Timestamp(Seconds(7), 0), 1LL},
                                                nss,
                                                BSON("_id" << 2),
                                                BSON("_id" << 2 << "b" << BSON_ARRAY(6 << 7)));

        WorkerMultikeyPathInfo pathInfo;
        collectWorkerMultikeyPathInfo(_opCtx.get(),
                                      {ApplierOperation{&seedDocA},
                                       ApplierOperation{&seedDocB},
                                       ApplierOperation{&opA},
                                       ApplierOperation{&opB}},
                                      &pathInfo);
        ASSERT_EQ(pathInfo.size(), 2UL);
        ASSERT_EQ("a_1", pathInfo[0].indexName);
        ASSERT_EQ(Timestamp(Seconds(6), 0), pathInfo[0].earliestTimestamp);
        ASSERT_EQ("b_1", pathInfo[1].indexName);
        ASSERT_EQ(Timestamp(Seconds(7), 0), pathInfo[1].earliestTimestamp);
    }
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncDoesNotAddWorkerMultikeyPathInfoOnCreateIndex) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));
    NamespaceString nss = makeNamespace("test");

    {
        auto op = makeCreateCollectionOplogEntry(
            _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    {
        auto doc = BSON("_id" << 1 << "a" << BSON_ARRAY(4 << 5));
        auto op = makeInsertDocumentOplogEntry({Timestamp(Seconds(2), 0), 1LL}, nss, doc);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    {
        auto keyPattern = BSON("a" << 1);
        auto op = makeCreateIndexOplogEntry(
            {Timestamp(Seconds(3), 0), 1LL}, nss, "a_1", keyPattern, kUuid);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }

    {
        auto doc = BSON("_id" << 2 << "a" << BSON_ARRAY(6 << 7));
        auto op = makeInsertDocumentOplogEntry({Timestamp(Seconds(4), 0), 1LL}, nss, doc);
        testWorkerMultikeyPaths(_opCtx.get(), op, 0UL);
    }
}

TEST_F(OplogApplierImplTest, OplogApplicationThreadFuncFailsWhenCollectionCreationTriesToMakeUUID) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));
    NamespaceString nss = makeNamespace("foo");
    auto op = makeCreateCollectionOplogEntry(
        _opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, CollectionOptions{});

    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kSecondary, false));
    std::vector<ApplierOperation> ops = {ApplierOperation{&op}};
    unittest::LogCaptureGuard logs;
    const bool dataIsConsistent = true;
    WorkerMultikeyPathInfo pathInfo;
    ASSERT_EQUALS(
        ErrorCodes::InvalidOptions,
        oplogApplier.applyOplogBatchPerWorker(_opCtx.get(), ops, pathInfo, dataIsConsistent));
    ASSERT_EQUALS(2,
                  logs.countBSONContainingSubset(BSON(
                      "attr" << BSON("opTime" << BSON("ts" << Timestamp(1, 0) << "t" << 1LL)))));
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncDisablesDocumentValidationWhileApplyingOperations) {
    NamespaceString nss = makeNamespace("local");
    bool onInsertsCalled = false;
    _opObserver->onInsertsFn =
        [&](OperationContext* opCtx, const NamespaceString&, const std::vector<BSONObj>&) {
            onInsertsCalled = true;
            ASSERT_FALSE(opCtx->writesAreReplicated());
            ASSERT_TRUE(
                DocumentValidationSettings::get(opCtx).isSchemaValidationDisabledForInternalOp());
        };
    createCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeInsertDocumentOplogEntry({Timestamp(Seconds(1), 0), 1LL}, nss, BSON("_id" << 0));
    ASSERT_OK(runOpSteadyState(op));
    ASSERT(onInsertsCalled);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncSetsVersionContextDecorationWhileApplyingOperations) {
    NamespaceString nss = makeNamespace("local");
    VersionContext vCtx{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()};
    auto op =
        BSON("op" << "c"
                  << "ns" << nss.getCommandNS().ns_forTest() << "wall" << Date_t() << "o"
                  << BSON("create" << nss.coll()) << "ts" << Timestamp(1, 1) << "ui" << UUID::gen()
                  << OplogEntryBase::kVersionContextFieldName << vCtx.toBSON());

    bool applyCmdCalled = false;
    _opObserver->onCreateCollectionFn = [&](OperationContext* opCtx,
                                            const NamespaceString& collNss,
                                            const CollectionOptions&,
                                            const BSONObj&,
                                            const boost::optional<CreateCollCatalogIdentifier>&,
                                            bool recordIdsReplicated) {
        applyCmdCalled = true;
        ASSERT_EQUALS(vCtx, VersionContext::getDecoration(opCtx));
    };
    auto entry = OplogEntry(op);
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));
    ASSERT_TRUE(applyCmdCalled);

    // The decoration must be unset after applying, so that it can not have an effect on other ops.
    ASSERT_EQUALS(VersionContext{}, VersionContext::getDecoration(_opCtx.get()));
}

TEST_F(
    OplogApplierImplTest,
    OplogApplicationThreadFuncPassesThroughApplyOplogEntryOrGroupedInsertsErrorAfterFailingToApplyOperation) {
    NamespaceString nss = makeNamespace("local");
    // Delete operation without _id in 'o' field.
    auto op = makeDeleteDocumentOplogEntry({Timestamp(Seconds(1), 0), 1LL}, nss, {});
    unittest::LogCaptureGuard logs;
    ASSERT_EQUALS(ErrorCodes::NoSuchKey, runOpSteadyState(op));
    ASSERT_EQUALS(1,
                  logs.countBSONContainingSubset(BSON(
                      "attr" << BSON("opTime" << BSON("ts" << Timestamp(1, 0) << "t" << 1LL)))));
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncPassesThroughApplyOplogEntryOrGroupedInsertsException) {
    NamespaceString nss = makeNamespace("local");
    bool onInsertsCalled = false;
    _opObserver->onInsertsFn =
        [&](OperationContext* opCtx, const NamespaceString&, const std::vector<BSONObj>&) {
            onInsertsCalled = true;
            uasserted(ErrorCodes::OperationFailed, "");
            MONGO_UNREACHABLE;
        };
    createCollectionWithUuid(_opCtx.get(), nss);
    auto op = makeInsertDocumentOplogEntry({Timestamp(Seconds(1), 0), 1LL}, nss, BSON("_id" << 0));
    unittest::LogCaptureGuard logs;
    ASSERT_EQUALS(ErrorCodes::OperationFailed, runOpSteadyState(op));
    ASSERT_EQUALS(1,
                  logs.countBSONContainingSubset(BSON(
                      "attr" << BSON("opTime" << BSON("ts" << Timestamp(1, 0) << "t" << 1LL)))));
    ASSERT(onInsertsCalled);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncSortsOperationsStablyByNamespaceBeforeApplying) {
    NamespaceString nss1 = NamespaceString::createNamespaceString_forTest("test.t1");
    NamespaceString nss2 = NamespaceString::createNamespaceString_forTest("test.t2");
    NamespaceString nss3 = NamespaceString::createNamespaceString_forTest("test.t3");

    const Seconds s(1);
    unsigned int i = 1;
    auto op1 = makeInsertDocumentOplogEntry({Timestamp(s, i++), 1LL}, nss1, BSON("_id" << 1));
    auto op2 = makeInsertDocumentOplogEntry({Timestamp(s, i++), 1LL}, nss1, BSON("_id" << 2));
    auto op3 = makeInsertDocumentOplogEntry({Timestamp(s, i++), 1LL}, nss2, BSON("_id" << 3));
    auto op4 = makeInsertDocumentOplogEntry({Timestamp(s, i++), 1LL}, nss3, BSON("_id" << 4));

    std::vector<NamespaceString> nssInserted;
    std::vector<BSONObj> docsInserted;
    bool onInsertsCalled = false;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            onInsertsCalled = true;
            for (const auto& doc : docs) {
                nssInserted.push_back(nss);
                docsInserted.push_back(doc);
            }
        };

    createCollectionWithUuid(_opCtx.get(), nss1);
    createCollectionWithUuid(_opCtx.get(), nss2);
    createCollectionWithUuid(_opCtx.get(), nss3);

    ASSERT_OK(runOpsSteadyState({op4, op1, op3, op2}));

    ASSERT_EQUALS(4U, nssInserted.size());
    ASSERT_EQUALS(nss1, nssInserted[0]);
    ASSERT_EQUALS(nss1, nssInserted[1]);
    ASSERT_EQUALS(nss2, nssInserted[2]);
    ASSERT_EQUALS(nss3, nssInserted[3]);

    ASSERT_EQUALS(4U, docsInserted.size());
    ASSERT_BSONOBJ_EQ(op1.getObject(), docsInserted[0]);
    ASSERT_BSONOBJ_EQ(op2.getObject(), docsInserted[1]);
    ASSERT_BSONOBJ_EQ(op3.getObject(), docsInserted[2]);
    ASSERT_BSONOBJ_EQ(op4.getObject(), docsInserted[3]);

    ASSERT(onInsertsCalled);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncGroupsInsertOperationByNamespaceBeforeApplying) {
    int seconds = 1;
    auto makeOp = [&seconds](const NamespaceString& nss) {
        auto t = seconds++;
        return makeInsertDocumentOplogEntry({Timestamp(Seconds(t), 0), 1LL}, nss, BSON("_id" << t));
    };
    NamespaceString nss1 = makeNamespace("test", "_1");
    NamespaceString nss2 = makeNamespace("test", "_2");
    auto createOp1 =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(seconds++), 0), 1LL}, nss1);
    auto createOp2 =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(seconds++), 0), 1LL}, nss2);
    auto insertOp1a = makeOp(nss1);
    auto insertOp1b = makeOp(nss1);
    auto insertOp2a = makeOp(nss2);
    auto insertOp2b = makeOp(nss2);

    // Each element in 'docsInserted' is a grouped insert operation.
    std::vector<std::vector<BSONObj>> docsInserted;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            docsInserted.push_back(docs);
        };

    std::vector<OplogEntry> ops = {
        createOp1, createOp2, insertOp1a, insertOp2a, insertOp1b, insertOp2b};
    ASSERT_OK(runOpsSteadyState(ops));

    ASSERT_EQUALS(2U, docsInserted.size());

    // Check grouped insert operations in namespace "nss1".
    const auto& group1 = docsInserted[0];
    ASSERT_EQUALS(2U, group1.size());
    ASSERT_BSONOBJ_EQ(insertOp1a.getObject(), group1[0]);
    ASSERT_BSONOBJ_EQ(insertOp1b.getObject(), group1[1]);

    // Check grouped insert operations in namespace "nss2".
    const auto& group2 = docsInserted[1];
    ASSERT_EQUALS(2U, group2.size());
    ASSERT_BSONOBJ_EQ(insertOp2a.getObject(), group2[0]);
    ASSERT_BSONOBJ_EQ(insertOp2b.getObject(), group2[1]);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncLimitsBatchCountWhenGroupingInsertOperation) {
    int seconds = 1;
    auto makeOp = [&seconds](const NamespaceString& nss) {
        auto t = seconds++;
        return makeInsertDocumentOplogEntry({Timestamp(Seconds(t), 0), 1LL}, nss, BSON("_id" << t));
    };
    NamespaceString nss = makeNamespace("test", "_1");
    auto createOp =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(seconds++), 0), 1LL}, nss);

    // Generate operations to apply:
    // {create}, {insert_1}, {insert_2}, .. {insert_(limit)}, {insert_(limit+1)}
    std::size_t limit = 64;
    std::vector<OplogEntry> insertOps;
    for (std::size_t i = 0; i < limit + 1; ++i) {
        insertOps.push_back(makeOp(nss));
    }
    std::vector<OplogEntry> operationsToApply;
    operationsToApply.push_back(createOp);
    std::copy(insertOps.begin(), insertOps.end(), std::back_inserter(operationsToApply));

    // Each element in 'docsInserted' is a grouped insert operation.
    std::vector<std::vector<BSONObj>> docsInserted;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            docsInserted.push_back(docs);
        };

    ASSERT_OK(runOpsSteadyState(operationsToApply));

    // applyOplogBatchPerWorker should combine operations as follows:
    // {create}, {grouped_insert}, {insert_(limit+1)}
    // Ignore {create} since we are only tracking inserts.
    ASSERT_EQUALS(2U, docsInserted.size());

    const auto& groupedInsertDocuments = docsInserted[0];
    ASSERT_EQUALS(limit, groupedInsertDocuments.size());
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& insertOp = insertOps[i];
        ASSERT_BSONOBJ_EQ(insertOp.getObject(), groupedInsertDocuments[i]);
    }

    // (limit + 1)-th insert operations should not be included in group of first (limit) inserts.
    const auto& singleInsertDocumentGroup = docsInserted[1];
    ASSERT_EQUALS(1U, singleInsertDocumentGroup.size());
    ASSERT_BSONOBJ_EQ(insertOps.back().getObject(), singleInsertDocumentGroup[0]);
}

// Create an 'insert' oplog operation of an approximate size in bytes. The '_id' of the oplog entry
// and its optime in seconds are given by the 'id' argument.
OplogEntry makeSizedInsertOp(const NamespaceString& nss, int size, int id) {
    return makeInsertDocumentOplogEntry({Timestamp(Seconds(id), 0), 1LL},
                                        nss,
                                        BSON("_id" << id << "data" << std::string(size, '*')));
};

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncLimitsBatchSizeWhenGroupingInsertOperations) {
    int seconds = 1;
    NamespaceString nss = makeNamespace("test");
    auto createOp =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(seconds++), 0), 1LL}, nss);

    // Create a sequence of insert ops that are too large to fit in one group.
    int maxBatchSize = write_ops::insertVectorMaxBytes;
    int opsPerBatch = 3;
    int opSize = maxBatchSize / opsPerBatch - 500;  // Leave some room for other oplog fields.

    // Create the insert ops.
    std::vector<OplogEntry> insertOps;
    int numOps = 4;
    for (int i = 0; i < numOps; i++) {
        insertOps.push_back(makeSizedInsertOp(nss, opSize, seconds++));
    }

    std::vector<OplogEntry> operationsToApply;
    operationsToApply.push_back(createOp);
    std::copy(insertOps.begin(), insertOps.end(), std::back_inserter(operationsToApply));

    // Each element in 'docsInserted' is a grouped insert operation.
    std::vector<std::vector<BSONObj>> docsInserted;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            docsInserted.push_back(docs);
        };

    // Apply the ops.
    ASSERT_OK(runOpsSteadyState(operationsToApply));

    // Applied ops should be as follows:
    // [ {create}, INSERT_GROUP{insert 1, insert 2, insert 3}, {insert 4} ]
    // Ignore {create} since we are only tracking inserts.
    ASSERT_EQUALS(2U, docsInserted.size());

    // Make sure the insert group was created correctly.
    const auto& groupedInsertOpArray = docsInserted[0];
    ASSERT_EQUALS(std::size_t(opsPerBatch), groupedInsertOpArray.size());
    for (int i = 0; i < opsPerBatch; ++i) {
        ASSERT_BSONOBJ_EQ(insertOps[i].getObject(), groupedInsertOpArray[i]);
    }

    // Check that the last op was applied individually.
    const auto& singleInsertDocumentGroup = docsInserted[1];
    ASSERT_EQUALS(1U, singleInsertDocumentGroup.size());
    ASSERT_BSONOBJ_EQ(insertOps[3].getObject(), singleInsertDocumentGroup[0]);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncAppliesOpIndividuallyWhenOpIndividuallyExceedsBatchSize) {
    int seconds = 1;
    NamespaceString nss = makeNamespace("test");
    auto createOp =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(seconds++), 0), 1LL}, nss);

    int maxBatchSize = write_ops::insertVectorMaxBytes;
    // Create an insert op that exceeds the maximum batch size by itself.
    auto insertOpLarge = makeSizedInsertOp(nss, maxBatchSize, seconds++);
    auto insertOpSmall = makeSizedInsertOp(nss, 100, seconds++);

    std::vector<OplogEntry> operationsToApply = {createOp, insertOpLarge, insertOpSmall};

    // Each element in 'docsInserted' is a grouped insert operation.
    std::vector<std::vector<BSONObj>> docsInserted;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            docsInserted.push_back(docs);
        };

    // Apply the ops.
    ASSERT_OK(runOpsSteadyState(operationsToApply));

    // Applied ops should be as follows:
    // [ {create}, {large insert} {small insert} ]
    // Ignore {create} since we are only tracking inserts.
    ASSERT_EQUALS(2U, docsInserted.size());

    ASSERT_EQUALS(1U, docsInserted[0].size());
    ASSERT_BSONOBJ_EQ(insertOpLarge.getObject(), docsInserted[0][0]);

    ASSERT_EQUALS(1U, docsInserted[1].size());
    ASSERT_BSONOBJ_EQ(insertOpSmall.getObject(), docsInserted[1][0]);
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncAppliesInsertOpsIndividuallyWhenUnableToCreateGroupByNamespace) {
    int seconds = 1;
    auto makeOp = [&seconds](const NamespaceString& nss) {
        auto t = seconds++;
        return makeInsertDocumentOplogEntry({Timestamp(Seconds(t), 0), 1LL}, nss, BSON("_id" << t));
    };

    auto testNs = fmt::format("test.{}_{}", unittest::getSuiteName(), unittest::getTestName());

    // Create a sequence of 3 'insert' ops that can't be grouped because they are from different
    // namespaces.
    std::vector<OplogEntry> operationsToApply = {
        makeOp(NamespaceString::createNamespaceString_forTest(testNs + "_1")),
        makeOp(NamespaceString::createNamespaceString_forTest(testNs + "_2")),
        makeOp(NamespaceString::createNamespaceString_forTest(testNs + "_3"))};

    for (const auto& oplogEntry : operationsToApply) {
        createCollectionWithUuid(_opCtx.get(), oplogEntry.getNss());
    }

    // Each element in 'docsInserted' is a grouped insert operation.
    std::vector<std::vector<BSONObj>> docsInserted;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            docsInserted.push_back(docs);
        };

    // Apply the ops.
    ASSERT_OK(runOpsSteadyState(operationsToApply));

    // Applied ops should be as follows i.e. no insert grouping:
    // [{insert 1}, {insert 2}, {insert 3}]
    ASSERT_EQ(operationsToApply.size(), docsInserted.size());
    for (std::size_t i = 0; i < operationsToApply.size(); i++) {
        const auto& group = docsInserted[i];
        ASSERT_EQUALS(1U, group.size()) << i;
        ASSERT_BSONOBJ_EQ(operationsToApply[i].getObject(), group[0]);
    }
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncFallsBackOnApplyingInsertsIndividuallyWhenGroupedInsertFails) {
    int seconds = 1;
    auto makeOp = [&seconds](const NamespaceString& nss) {
        auto t = seconds++;
        return makeInsertDocumentOplogEntry({Timestamp(Seconds(t), 0), 1LL}, nss, BSON("_id" << t));
    };
    NamespaceString nss = makeNamespace("test", "_1");
    auto createOp =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(seconds++), 0), 1LL}, nss);

    // Generate operations to apply:
    // {create}, {insert_1}, {insert_2}, .. {insert_(limit)}, {insert_(limit+1)}
    std::size_t limit = 64;
    std::vector<OplogEntry> insertOps;
    for (std::size_t i = 0; i < limit + 1; ++i) {
        insertOps.push_back(makeOp(nss));
    }
    std::vector<OplogEntry> operationsToApply;
    operationsToApply.push_back(createOp);
    std::copy(insertOps.begin(), insertOps.end(), std::back_inserter(operationsToApply));

    // Each element in 'docsInserted' is a grouped insert operation.
    std::vector<std::vector<BSONObj>> docsInserted;
    std::size_t numFailedGroupedInserts = 0;
    _opObserver->onInsertsFn =
        [&](OperationContext*, const NamespaceString& nss, const std::vector<BSONObj>& docs) {
            // Reject grouped insert operations.
            if (docs.size() > 1U) {
                numFailedGroupedInserts++;
                uasserted(ErrorCodes::OperationFailed, "grouped inserts not supported");
            }
            docsInserted.push_back(docs);
        };

    ASSERT_OK(runOpsSteadyState(operationsToApply));

    // On failing to apply the grouped insert operation, applyOplogBatchPerWorker should
    // apply the operations as given in "operationsToApply": {create}, {insert_1}, {insert_2}, ..
    // {insert_(limit)}, {insert_(limit+1)} Ignore {create} since we are only tracking inserts.
    ASSERT_EQUALS(limit + 1, docsInserted.size());

    for (std::size_t i = 0; i < limit + 1; ++i) {
        const auto& insertOp = insertOps[i];
        const auto& group = docsInserted[i];
        ASSERT_EQUALS(1U, group.size()) << i;
        ASSERT_BSONOBJ_EQ(insertOp.getObject(), group[0]);
    }

    // Ensure that applyOplogBatchPerWorker does not attempt to group remaining operations
    // in first failed grouped insert operation.
    ASSERT_EQUALS(1U, numFailedGroupedInserts);
}

TEST_F(OplogApplierImplTest, ApplyGroupIgnoresUpdateOperationIfDocumentIsMissingFromSyncSource) {
    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kInitialSync));
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    {
        Lock::GlobalWrite globalLock(_opCtx.get());
        bool justCreated = false;
        auto databaseHolder = DatabaseHolder::get(_opCtx.get());
        auto db = databaseHolder->openDb(_opCtx.get(), nss.dbName(), &justCreated);
        ASSERT_TRUE(db);
        ASSERT_TRUE(justCreated);
    }
    auto op = makeUpdateDocumentOplogEntry(
        {Timestamp(Seconds(1), 0), 1LL}, nss, BSON("_id" << 0), BSON("_id" << 0 << "x" << 2));
    std::vector<ApplierOperation> ops = {ApplierOperation{&op}};
    WorkerMultikeyPathInfo pathInfo;
    const bool dataIsConsistent = true;
    ASSERT_OK(oplogApplier.applyOplogBatchPerWorker(_opCtx.get(), ops, pathInfo, dataIsConsistent));

    // Since the document was missing when we cloned data from the sync source, the collection
    // referenced by the failed operation should not be automatically created.
    ASSERT_FALSE(acquireCollForRead(_opCtx.get(), nss).exists());
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncSkipsDocumentOnNamespaceNotFoundDuringInitialSync) {
    BSONObj emptyDoc;
    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kInitialSync));
    NamespaceString nss = makeNamespace("local");
    NamespaceString badNss = makeNamespace("local", "bad");
    auto doc1 = BSON("_id" << 1);
    auto doc2 = BSON("_id" << 2);
    auto doc3 = BSON("_id" << 3);
    auto op0 = makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss);
    auto op1 = makeInsertDocumentOplogEntry({Timestamp(Seconds(2), 0), 1LL}, nss, doc1);
    auto op2 = makeInsertDocumentOplogEntry({Timestamp(Seconds(3), 0), 1LL}, badNss, doc2);
    auto op3 = makeInsertDocumentOplogEntry({Timestamp(Seconds(4), 0), 1LL}, nss, doc3);
    std::vector<ApplierOperation> ops = {ApplierOperation{&op0},
                                         ApplierOperation{&op1},
                                         ApplierOperation{&op2},
                                         ApplierOperation{&op3}};
    WorkerMultikeyPathInfo pathInfo;
    const bool dataIsConsistent = true;
    ASSERT_OK(oplogApplier.applyOplogBatchPerWorker(_opCtx.get(), ops, pathInfo, dataIsConsistent));

    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(doc1, unittest::assertGet(collectionReader.next()));
    ASSERT_BSONOBJ_EQ(doc3, unittest::assertGet(collectionReader.next()));
    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, collectionReader.next().getStatus());
}

TEST_F(OplogApplierImplTest,
       OplogApplicationThreadFuncSkipsIndexCreationOnNamespaceNotFoundDuringInitialSync) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));
    BSONObj emptyDoc;
    TestApplyOplogGroupApplier oplogApplier(
        nullptr, nullptr, OplogApplier::Options(OplogApplication::Mode::kInitialSync));
    NamespaceString nss = makeNamespace("test");
    NamespaceString badNss = makeNamespace("test", "bad");
    auto doc1 = BSON("_id" << 1);
    auto keyPattern = BSON("a" << 1);
    auto doc3 = BSON("_id" << 3);
    auto op0 =
        makeCreateCollectionOplogEntry(_opCtx.get(), {Timestamp(Seconds(1), 0), 1LL}, nss, kUuid);
    auto op1 = makeInsertDocumentOplogEntry({Timestamp(Seconds(2), 0), 1LL}, nss, doc1);
    auto op2 = makeCreateIndexOplogEntry(
        {Timestamp(Seconds(3), 0), 1LL}, badNss, "a_1", keyPattern, kUuid);
    auto op3 = makeInsertDocumentOplogEntry({Timestamp(Seconds(4), 0), 1LL}, nss, doc3);
    std::vector<ApplierOperation> ops = {ApplierOperation{&op0},
                                         ApplierOperation{&op1},
                                         ApplierOperation{&op2},
                                         ApplierOperation{&op3}};
    WorkerMultikeyPathInfo pathInfo;
    const bool dataIsConsistent = true;
    ASSERT_OK(oplogApplier.applyOplogBatchPerWorker(_opCtx.get(), ops, pathInfo, dataIsConsistent));

    CollectionReader collectionReader(_opCtx.get(), nss);
    ASSERT_BSONOBJ_EQ(doc1, unittest::assertGet(collectionReader.next()));
    ASSERT_BSONOBJ_EQ(doc3, unittest::assertGet(collectionReader.next()));
    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, collectionReader.next().getStatus());

    // 'badNss' collection should not be implicitly created while attempting to create an index.
    ASSERT_FALSE(acquireCollForRead(_opCtx.get(), badNss).exists());
}

TEST_F(IdempotencyTest, Geo2dsphereIndexFailedOnUpdate) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));
    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto insertOp = insert(fromjson("{_id: 1, loc: 'hi'}"));
    auto updateOp = update(1,
                           update_oplog_entry::makeDeltaOplogEntry(BSON(
                               doc_diff::kUpdateSectionFieldName << fromjson("{loc: [1, 2]}"))));
    auto indexOp =
        buildIndex(fromjson("{loc: '2dsphere'}"), BSON("2dsphereIndexVersion" << 3), kUuid);

    auto ops = {insertOp, updateOp, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto updateOp2 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(BSON(
                                doc_diff::kUpdateSectionFieldName << fromjson("{loc: 'hi'}"))));
    auto status = runOpInitialSync(updateOp2);
    ASSERT_EQ(status.code(), ErrorCodes::GeoKeyExtractionFailed);
}

TEST_F(IdempotencyTest, Geo2dsphereIndex) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));
    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto indexOp =
        buildIndex(fromjson("{loc: '2dsphere'}"), BSON("2dsphereIndexVersion" << 3), kUuid);
    auto dropIndexOp = dropIndex("loc_index", kUuid);
    auto insertOp = insert(fromjson("{_id: 1, loc: 'hi'}"));

    auto ops = {indexOp, dropIndexOp, insertOp};
    testOpsAreIdempotent(ops);
}

TEST_F(IdempotencyTest, Geo2dIndex) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));
    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto insertOp = insert(fromjson("{_id: 1, loc: [1]}"));
    auto updateOp = update(1,
                           update_oplog_entry::makeDeltaOplogEntry(BSON(
                               doc_diff::kUpdateSectionFieldName << fromjson("{loc: [1, 2]}"))));
    auto indexOp = buildIndex(fromjson("{loc: '2d'}"), BSONObj(), kUuid);

    auto ops = {insertOp, updateOp, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto updateOp2 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(
                                BSON(doc_diff::kUpdateSectionFieldName << fromjson("{loc: [1]}"))));
    auto status = runOpInitialSync(updateOp2);
    ASSERT_EQ(status.code(), 13068);
}

TEST_F(IdempotencyTest, UniqueKeyIndex) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));
    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto insertOp = insert(fromjson("{_id: 1, x: 5}"));
    auto updateOp = update(1,
                           update_oplog_entry::makeDeltaOplogEntry(
                               BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 6}"))));
    auto insertOp2 = insert(fromjson("{_id: 2, x: 5}"));
    auto indexOp = buildIndex(fromjson("{x: 1}"), fromjson("{unique: true}"), kUuid);

    auto ops = {insertOp, updateOp, insertOp2, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto updateOp2 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(
                                BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 5}"))));
    auto status = runOpInitialSync(updateOp2);
    ASSERT_EQ(status.code(), ErrorCodes::DuplicateKey);
}

TEST_F(IdempotencyTest, ParallelArrayError) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    ASSERT_OK(runOpInitialSync(insert(fromjson("{_id: 1}"))));

    auto updateOp1 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(BSON(
                                doc_diff::kUpdateSectionFieldName << fromjson("{x: [1, 2]}"))));
    auto updateOp2 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(
                                BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 1}"))));
    auto updateOp3 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(BSON(
                                doc_diff::kUpdateSectionFieldName << fromjson("{y: [3, 4]}"))));

    auto indexOp = buildIndex(fromjson("{x: 1, y: 1}"), BSONObj(), kUuid);

    auto ops = {updateOp1, updateOp2, updateOp3, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto status = runOpsInitialSync(ops);
    ASSERT_EQ(status.code(), ErrorCodes::CannotIndexParallelArrays);
}

TEST_F(IdempotencyTest, IndexWithDifferentOptions) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    ASSERT_OK(runOpInitialSync(insert(fromjson("{_id: 1, x: 'hi'}"))));

    auto indexOp1 =
        buildIndex(fromjson("{x: 'text'}"), fromjson("{default_language: 'spanish'}"), kUuid);
    auto dropIndexOp = dropIndex("x_index", kUuid);
    auto indexOp2 =
        buildIndex(fromjson("{x: 'text'}"), fromjson("{default_language: 'english'}"), kUuid);

    auto ops = {indexOp1, dropIndexOp, indexOp2};
    testOpsAreIdempotent(ops);
}

TEST_F(IdempotencyTest, TextIndexDocumentHasNonStringLanguageField) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto insertOp = insert(fromjson("{_id: 1, x: 'words to index', language: 1}"));
    auto updateOp =
        update(1,
               update_oplog_entry::makeDeltaOplogEntry(
                   BSON(doc_diff::kDeleteSectionFieldName << fromjson("{language: false}"))));
    auto indexOp = buildIndex(fromjson("{x: 'text'}"), BSONObj(), kUuid);

    auto ops = {insertOp, updateOp, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto updateOp2 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(BSON(
                                doc_diff::kUpdateSectionFieldName << fromjson("{language: 1}"))));
    auto status = runOpInitialSync(updateOp2);
    ASSERT_EQ(status.code(), 17261);
}

TEST_F(IdempotencyTest, InsertDocumentWithNonStringLanguageFieldWhenTextIndexExists) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto indexOp = buildIndex(fromjson("{x: 'text'}"), BSONObj(), kUuid);
    auto dropIndexOp = dropIndex("x_index", kUuid);
    auto insertOp = insert(fromjson("{_id: 1, x: 'words to index', language: 1}"));

    auto ops = {indexOp, dropIndexOp, insertOp};
    testOpsAreIdempotent(ops);
}

TEST_F(IdempotencyTest, TextIndexDocumentHasNonStringLanguageOverrideField) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto insertOp = insert(fromjson("{_id: 1, x: 'words to index', y: 1}"));
    auto updateOp = update(1,
                           update_oplog_entry::makeDeltaOplogEntry(
                               BSON(doc_diff::kDeleteSectionFieldName << fromjson("{y: false}"))));
    auto indexOp = buildIndex(fromjson("{x: 'text'}"), fromjson("{language_override: 'y'}"), kUuid);

    auto ops = {insertOp, updateOp, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto updateOp2 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(
                                BSON(doc_diff::kUpdateSectionFieldName << fromjson("{y: 1}"))));
    auto status = runOpInitialSync(updateOp2);
    ASSERT_EQ(status.code(), 17261);
}

TEST_F(IdempotencyTest, InsertDocumentWithNonStringLanguageOverrideFieldWhenTextIndexExists) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto indexOp = buildIndex(fromjson("{x: 'text'}"), fromjson("{language_override: 'y'}"), kUuid);
    auto dropIndexOp = dropIndex("x_index", kUuid);
    auto insertOp = insert(fromjson("{_id: 1, x: 'words to index', y: 1}"));

    auto ops = {indexOp, dropIndexOp, insertOp};
    testOpsAreIdempotent(ops);
}

TEST_F(IdempotencyTest, TextIndexDocumentHasUnknownLanguage) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto insertOp = insert(fromjson("{_id: 1, x: 'words to index', language: 'bad'}"));
    auto updateOp =
        update(1,
               update_oplog_entry::makeDeltaOplogEntry(
                   BSON(doc_diff::kDeleteSectionFieldName << fromjson("{language: false}"))));
    auto indexOp = buildIndex(fromjson("{x: 'text'}"), BSONObj(), kUuid);

    auto ops = {insertOp, updateOp, indexOp};
    testOpsAreIdempotent(ops);

    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto updateOp2 =
        update(1,
               update_oplog_entry::makeDeltaOplogEntry(
                   BSON(doc_diff::kUpdateSectionFieldName << fromjson("{language: 'bad'}"))));
    auto status = runOpInitialSync(updateOp2);
    ASSERT_EQ(status.code(), 17262);
}

TEST_F(IdempotencyTest, CreateCollectionWithValidation) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto uuid = kUuid;
    auto runOpsAndValidate = [this, uuid]() {
        auto options1 = CollectionOptions{
            .uuid = uuid, .validator = fromjson("{'phone' : {'$type' : 'string' } }")};
        auto createColl1 =
            makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), _nss, options1);
        auto dropColl = makeCommandOplogEntry(nextOpTime(), _nss, BSON("drop" << _nss.coll()));

        auto options2 = CollectionOptions{
            .uuid = uuid, .validator = fromjson("{'phone' : {'$type' : 'number' } }")};
        auto createColl2 =
            makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), _nss, options2);

        auto ops = {createColl1, dropColl, createColl2};
        ASSERT_OK(runOpsInitialSync(ops));
        auto state = validate(_nss);

        return state;
    };

    auto state1 = runOpsAndValidate();
    auto state2 = runOpsAndValidate();
    ASSERT_EQUALS(state1, state2);
}

TEST_F(IdempotencyTest, CreateCollectionWithCollation) {
    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));
    UUID uuid = UUID::gen();

    auto runOpsAndValidate = [this, uuid]() {
        auto collationOpts =
            BSON("locale" << "en"
                          << "caseLevel" << false << "caseFirst"
                          << "off"
                          << "strength" << 1 << "numericOrdering" << false << "alternate"
                          << "non-ignorable"
                          << "maxVariable"
                          << "punct"
                          << "normalization" << false << "backwards" << false << "version"
                          << "57.1");
        CollectionOptions options{
            .uuid = uuid,
            .idIndex = BSON("collation" << collationOpts << "key" << BSON("_id" << 1) << "name"
                                        << IndexConstants::kIdIndexName << "v" << 2),

            .collation = collationOpts};
        auto createColl = makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), _nss, options);
        auto insertOp1 = insert(fromjson("{ _id: 'foo' }"));
        auto updateOp1 = update("foo",
                                update_oplog_entry::makeDeltaOplogEntry(
                                    BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 2}"))));
        auto deleteOp1 =
            makeDeleteDocumentOplogEntry(nextOpTime(), _nss, fromjson("{ _id: 'foo' }"));
        auto insertOp2 = insert(fromjson("{ _id: 'Foo', x: 1 }"));
        auto updateOp2 = update("Foo",
                                update_oplog_entry::makeDeltaOplogEntry(
                                    BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 2}"))));

        // We don't drop and re-create the collection since we don't have ways
        // to wait until second-phase drop to completely finish.
        auto ops = {createColl, insertOp1, updateOp1, deleteOp1, insertOp2, updateOp2};
        ASSERT_OK(runOpsInitialSync(ops));
        auto state = validate(_nss);

        return state;
    };

    auto state1 = runOpsAndValidate();
    auto state2 = runOpsAndValidate();
    ASSERT_EQUALS(state1, state2);
}

TEST_F(IdempotencyTest, CreateCollectionWithView) {
    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));
    CollectionOptions options;
    options.uuid = kUuid;

    // Create data collection
    ASSERT_OK(runOpInitialSync(createCollection()));
    // Create "system.views" collection
    auto viewNss = NamespaceString::makeSystemDotViewsNamespace(_nss.dbName());
    ASSERT_OK(runOpInitialSync(
        makeCreateCollectionOplogEntry(_opCtx.get(), nextOpTime(), viewNss, options)));

    auto viewDoc = BSON(
        "_id"
        << NamespaceString::createNamespaceString_forTest(_nss.db_forTest(), "view").ns_forTest()
        << "viewOn" << _nss.coll() << "pipeline" << fromjson("[ { '$project' : { 'x' : 1 } } ]"));
    auto insertViewOp = makeInsertDocumentOplogEntry(nextOpTime(), viewNss, viewDoc);
    auto dropColl = makeCommandOplogEntry(nextOpTime(), _nss, BSON("drop" << _nss.coll()));

    auto ops = {insertViewOp, dropColl};
    testOpsAreIdempotent(ops);
}

TEST_F(IdempotencyTest, CollModNamespaceNotFound) {
    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    ASSERT_OK(runOpInitialSync(
        buildIndex(BSON("createdAt" << 1), BSON("expireAfterSeconds" << 3600), kUuid)));

    auto indexChange = fromjson("{keyPattern: {createdAt:1}, expireAfterSeconds:4000}");
    auto collModCmd = BSON("collMod" << _nss.coll() << "index" << indexChange);
    auto collModOp =
        makeCommandOplogEntry(nextOpTime(), _nss, collModCmd, /*object2=*/boost::none, kUuid);
    auto dropCollOp = makeCommandOplogEntry(
        nextOpTime(), _nss, BSON("drop" << _nss.coll()), /*object2=*/boost::none, kUuid);

    auto ops = {collModOp, dropCollOp};
    testOpsAreIdempotent(ops);
}

TEST_F(IdempotencyTest, CollModIndexNotFound) {
    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    ASSERT_OK(runOpInitialSync(
        buildIndex(BSON("createdAt" << 1), BSON("expireAfterSeconds" << 3600), kUuid)));

    auto indexChange = fromjson("{keyPattern: {createdAt:1}, expireAfterSeconds:4000}");
    auto collModCmd = BSON("collMod" << _nss.coll() << "index" << indexChange);
    auto collModOp =
        makeCommandOplogEntry(nextOpTime(), _nss, collModCmd, /*object2=*/boost::none, kUuid);
    auto dropIndexOp = dropIndex("createdAt_index", kUuid);

    auto ops = {collModOp, dropIndexOp};
    testOpsAreIdempotent(ops);
}

using IdempotencyTestDeathTest = IdempotencyTest;
DEATH_TEST_F(IdempotencyTestDeathTest, CannotCreateIndexForApplyOpsOnPrimary, "invariant") {
    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    auto indexOp = buildIndex(fromjson("{x: 'text'}"), BSONObj(), kUuid);
    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_PRIMARY));
    auto status = runOpsInitialSync({indexOp});
}

TEST_F(OplogApplierImplTest, FailOnDropFCVCollection) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto fcvNS(NamespaceString::kServerConfigurationNamespace);
    auto cmd = BSON("drop" << fcvNS.coll());
    auto op = makeCommandOplogEntry(nextOpTime(), fcvNS, cmd);
    ASSERT_EQUALS(runOpInitialSync(op), ErrorCodes::OplogOperationUnsupported);
}

TEST_F(OplogApplierImplTest, FailOnInsertFCVDocument) {
    auto fcvNS(NamespaceString::kServerConfigurationNamespace);
    ::mongo::repl::createCollection(_opCtx.get(), fcvNS, CollectionOptions());
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto op = makeInsertDocumentOplogEntry(
        nextOpTime(), fcvNS, BSON("_id" << multiversion::kParameterName));
    ASSERT_EQUALS(runOpInitialSync(op), ErrorCodes::OplogOperationUnsupported);
}

TEST_F(OplogApplierImplTest, FailOnUpgradeDowngradeViewlessTimeseriesInInitialSync) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto nss = NamespaceString::createNamespaceString_forTest("test", "coll");
    auto cmd = BSON("upgradeDowngradeViewlessTimeseries" << nss.coll() << "isUpgrade" << true);
    auto op = makeCommandOplogEntry(nextOpTime(), nss, cmd);
    ASSERT_EQUALS(runOpInitialSync(op), ErrorCodes::OplogOperationUnsupported);
}

TEST_F(IdempotencyTest, InsertToFCVCollectionBesidesFCVDocumentSucceeds) {
    auto fcvNS(NamespaceString::kServerConfigurationNamespace);
    ::mongo::repl::createCollection(_opCtx.get(), fcvNS, CollectionOptions());
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto op = makeInsertDocumentOplogEntry(nextOpTime(), fcvNS, BSON("_id" << "other"));
    ASSERT_OK(runOpInitialSync(op));
}

TEST_F(IdempotencyTest, DropDatabaseSucceeds) {
    // Choose `system.profile` so the storage engine doesn't expect the drop to be timestamped.
    auto ns = NamespaceString::createNamespaceString_forTest("foo.system.profile");
    ::mongo::repl::createCollection(_opCtx.get(), ns, CollectionOptions());
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto op = makeCommandOplogEntry(nextOpTime(), ns, BSON("dropDatabase" << 1));
    ASSERT_OK(runOpInitialSync(op));
}

TEST_F(OplogApplierImplTest, DropDatabaseSucceedsInRecovering) {
    // Choose `system.profile` so the storage engine doesn't expect the drop to be timestamped.
    auto ns = NamespaceString::createNamespaceString_forTest("foo.system.profile");
    ::mongo::repl::createCollection(_opCtx.get(), ns, CollectionOptions());
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    auto op = makeCommandOplogEntry(nextOpTime(), ns, BSON("dropDatabase" << 1));
    ASSERT_OK(runOpSteadyState(op));
}

TEST_F(OplogApplierImplTest, DropIdentCommandDropsPendingIdentAtOpTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto storageEngine = serviceContext->getStorageEngine();
    const std::string ident = storageEngine->generateNewInternalIdent();

    {
        auto ru = storageEngine->newRecoveryUnit();
        StorageWriteTransaction swt(*ru);
        auto& provider =
            rss::ReplicatedStorageService::get(getGlobalServiceContext()).getPersistenceProvider();
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(provider, *ru, nss, ident, {}));
        swt.commit();
    }
    {
        auto ru = storageEngine->newRecoveryUnit();
        ASSERT_TRUE(storageEngine->getEngine()->hasIdent(*ru, ident));
    }

    const Timestamp pendingDropTs(20, 0);
    {
        auto identRef = std::make_shared<Ident>(ident);
        storageEngine->addDropPendingIdent(StorageEngine::OldestTimestamp{pendingDropTs}, identRef);
    }

    auto op = makeCommandOplogEntry(OpTime(Timestamp(21, 0), 1),
                                    NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                                    BSON("dropIdent" << ident));
    ASSERT_OK(runOpSteadyState(op));

    {
        auto ru = storageEngine->newRecoveryUnit();
        ASSERT_FALSE(storageEngine->getEngine()->hasIdent(*ru, ident));
    }
}

TEST_F(OplogApplierImplWithFastAutoAdvancingClockTest, LogSlowOpApplicationWhenSuccessful) {
    // This duration is greater than "slowMS", so the op would be considered slow.
    auto applyDuration = serverGlobalParams.slowMS.load() * 10;

    // We are inserting into an existing collection.
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    repl::createCollection(_opCtx.get(), nss, {});
    auto entry = makeOplogEntry(OpTypeEnum::kInsert, nss, {});

    unittest::LogCaptureGuard logs;
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));

    ASSERT_EQUALS(
        1,
        logs.countBSONContainingSubset(BSON(
            "attr" << BSON("CRUD" << BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "v" << 2 << "op"
                                               << "i"
                                               << "ns"
                                               << "test.t"
                                               << "wall" << Date_t::fromMillisSinceEpoch(0))
                                  << "durationMillis" << applyDuration))));
}

TEST_F(OplogApplierImplWithFastAutoAdvancingClockTest, DoNotLogSlowOpApplicationWhenFailed) {
    // This duration is greater than "slowMS", so the op would be considered slow.
    auto applyDuration = serverGlobalParams.slowMS.load() * 10;

    // We are trying to insert into a non-existing database.
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    auto entry = makeOplogEntry(OpTypeEnum::kInsert, nss, {});

    unittest::LogCaptureGuard logs;
    ASSERT_THROWS(_applyOplogEntryOrGroupedInsertsWrapper(
                      _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary),
                  ExceptionFor<ErrorCodes::NamespaceNotFound>);

    // Use a builder for easier escaping. We expect the operation to *not* be logged
    // even thought it was slow, since we couldn't apply it successfully.
    StringBuilder expected;
    expected << "applied op: CRUD { op: \"i\", ns: \"test.t\", o: { _id: 0 }, ts: Timestamp(1, 1), "
                "t: 1, h: 1, v: 2 }, took "
             << applyDuration << "ms";
    ASSERT_EQUALS(0, logs.countTextContaining(expected.str()));
}

TEST_F(OplogApplierImplWithSlowAutoAdvancingClockTest, DoNotLogNonSlowOpApplicationWhenSuccessful) {
    // This duration is below "slowMS", so the op would *not* be considered slow.
    auto applyDuration = serverGlobalParams.slowMS.load() / 10;

    // We are inserting into an existing collection.
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.t");
    repl::createCollection(_opCtx.get(), nss, {});
    auto entry = makeOplogEntry(OpTypeEnum::kInsert, nss, {});

    unittest::LogCaptureGuard logs;
    ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
        _opCtx.get(), ApplierOperation{&entry}, OplogApplication::Mode::kSecondary));

    // Use a builder for easier escaping. We expect the operation to *not* be logged,
    // since it wasn't slow to apply.
    StringBuilder expected;
    expected << "applied op: CRUD { op: \"i\", ns: \"test.t\", o: { _id: 0 }, ts: Timestamp(1, 1), "
                "t: 1, h: 1, v: 2 }, took "
             << applyDuration << "ms";
    ASSERT_EQUALS(0, logs.countTextContaining(expected.str()));
}

class OplogApplierImplTxnTableTest : public OplogApplierImplTest {
public:
    void setUp() override {
        OplogApplierImplTest::setUp();

        // This fixture sets up some replication, but notably omits installing an OpObserverImpl.
        // This state causes collection creation to timestamp catalog writes, but secondary index
        // creation does not. We use an UnreplicatedWritesBlock to avoid timestamping any of the
        // catalog setup.
        repl::UnreplicatedWritesBlock noRep(_opCtx.get());

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(_opCtx.get());
        mongoDSessionCatalog->onStepUp(_opCtx.get());

        DBDirectClient client(_opCtx.get());
        BSONObj result;
        ASSERT(client.runCommand(kNs.dbName(), BSON("create" << kNs.coll()), result));
    }

    /**
     * Creates an OplogEntry with given parameters and preset defaults for this test suite.
     */
    repl::OplogEntry makeOplogEntry(const NamespaceString& ns,
                                    repl::OpTime opTime,
                                    repl::OpTypeEnum opType,
                                    BSONObj object,
                                    boost::optional<BSONObj> object2,
                                    const OperationSessionInfo& sessionInfo,
                                    Date_t wallClockTime) {
        return {repl::DurableOplogEntry(
            opTime,         // optime
            opType,         // opType
            ns,             // namespace
            boost::none,    // uuid
            boost::none,    // fromMigrate
            boost::none,    // checkExistenceForDiffInsert
            boost::none,    // versionContext
            0,              // version
            object,         // o
            object2,        // o2
            sessionInfo,    // sessionInfo
            boost::none,    // false
            wallClockTime,  // wall clock time
            {},             // statement ids
            boost::none,    // optime of previous write within same transaction
            boost::none,    // pre-image optime
            boost::none,    // post-image optime
            boost::none,    // ShardId of resharding recipient
            boost::none,    // _id
            boost::none)};  // needsRetryImage
    }

    /**
     * Creates an OplogEntry with given parameters and preset defaults for this test suite.
     */
    repl::OplogEntry makeOplogEntryForMigrate(const NamespaceString& ns,
                                              repl::OpTime opTime,
                                              repl::OpTypeEnum opType,
                                              BSONObj object,
                                              boost::optional<BSONObj> object2,
                                              const OperationSessionInfo& sessionInfo,
                                              Date_t wallClockTime) {
        return {repl::DurableOplogEntry(
            opTime,         // optime
            opType,         // opType
            ns,             // namespace
            boost::none,    // uuid
            true,           // fromMigrate
            boost::none,    // checkExistenceForDiffInsert
            boost::none,    // versionContext
            0,              // version
            object,         // o
            object2,        // o2
            sessionInfo,    // sessionInfo
            boost::none,    // false
            wallClockTime,  // wall clock time
            {},             // statement ids
            boost::none,    // optime of previous write within same transaction
            boost::none,    // pre-image optime
            boost::none,    // post-image optime
            boost::none,    // ShardId of resharding recipient
            boost::none,    // _id
            boost::none)};  // needsRetryImage
    }

    void checkTxnTable(const OperationSessionInfo& sessionInfo,
                       const repl::OpTime& expectedOpTime,
                       Date_t expectedWallClock) {
        invariant(sessionInfo.getSessionId());
        invariant(sessionInfo.getTxnNumber());

        repl::checkTxnTable(_opCtx.get(),
                            *sessionInfo.getSessionId(),
                            *sessionInfo.getTxnNumber(),
                            expectedOpTime,
                            expectedWallClock,
                            {},
                            {});
    }

    static const NamespaceString& nss() {
        return kNs;
    }

private:
    static const NamespaceString kNs;
};

const NamespaceString OplogApplierImplTxnTableTest::kNs =
    NamespaceString::createNamespaceString_forTest("test.foo");

TEST_F(OplogApplierImplTxnTableTest, SimpleWriteWithTxn) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    const auto date = Date_t::now();

    auto insertOp = makeOplogEntry(nss(),
                                   {Timestamp(1, 0), 1},
                                   repl::OpTypeEnum::kInsert,
                                   BSON("_id" << 1),
                                   boost::none,
                                   sessionInfo,
                                   date);

    auto workerPool = makeReplWorkerPool();

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOp}));

    checkTxnTable(sessionInfo, {Timestamp(1, 0), 1}, date);
}

TEST_F(OplogApplierImplTxnTableTest, WriteWithTxnMixedWithDirectWriteToTxnTable) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    const auto date = Date_t::now();

    auto insertOp = makeOplogEntry(nss(),
                                   {Timestamp(1, 0), 1},
                                   repl::OpTypeEnum::kInsert,
                                   BSON("_id" << 1),
                                   boost::none,
                                   sessionInfo,
                                   date);

    auto deleteOp = makeOplogEntry(NamespaceString::kSessionTransactionsTableNamespace,
                                   {Timestamp(2, 0), 1},
                                   repl::OpTypeEnum::kDelete,
                                   BSON("_id" << sessionInfo.getSessionId()->toBSON()),
                                   boost::none,
                                   {},
                                   Date_t::now());

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOp, deleteOp}));

    ASSERT_FALSE(docExists(
        _opCtx.get(),
        NamespaceString::kSessionTransactionsTableNamespace,
        BSON(SessionTxnRecord::kSessionIdFieldName << sessionInfo.getSessionId()->toBSON())));
}

TEST_F(OplogApplierImplTxnTableTest, InterleavedWriteWithTxnMixedWithDirectDeleteToTxnTable) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    auto date = Date_t::now();

    auto insertOp = makeOplogEntry(nss(),
                                   {Timestamp(1, 0), 1},
                                   repl::OpTypeEnum::kInsert,
                                   BSON("_id" << 1),
                                   boost::none,
                                   sessionInfo,
                                   date);

    auto deleteOp = makeOplogEntry(NamespaceString::kSessionTransactionsTableNamespace,
                                   {Timestamp(2, 0), 1},
                                   repl::OpTypeEnum::kDelete,
                                   BSON("_id" << sessionInfo.getSessionId()->toBSON()),
                                   boost::none,
                                   {},
                                   Date_t::now());

    date = Date_t::now();
    sessionInfo.setTxnNumber(7);
    auto insertOp2 = makeOplogEntry(nss(),
                                    {Timestamp(3, 0), 2},
                                    repl::OpTypeEnum::kInsert,
                                    BSON("_id" << 6),
                                    boost::none,
                                    sessionInfo,
                                    date);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOp, deleteOp, insertOp2}));

    checkTxnTable(sessionInfo, {Timestamp(3, 0), 2}, date);
}

TEST_F(OplogApplierImplTxnTableTest, InterleavedWriteWithTxnMixedWithDirectUpdateToTxnTable) {
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    auto date = Date_t::now();

    auto insertOp = makeOplogEntry(nss(),
                                   {Timestamp(1, 0), 1},
                                   repl::OpTypeEnum::kInsert,
                                   BSON("_id" << 1),
                                   boost::none,
                                   sessionInfo,
                                   date);

    repl::OpTime newWriteOpTime(Timestamp(2, 0), 1);
    auto updateOp = makeOplogEntry(
        NamespaceString::kSessionTransactionsTableNamespace,
        {Timestamp(4, 0), 1},
        repl::OpTypeEnum::kUpdate,
        update_oplog_entry::makeDeltaOplogEntry(
            BSON(doc_diff::kUpdateSectionFieldName << BSON("lastWriteOpTime" << newWriteOpTime))),
        BSON("_id" << sessionInfo.getSessionId()->toBSON()),
        {},
        Date_t::now());

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOp, updateOp}));

    checkTxnTable(sessionInfo, newWriteOpTime, date);
}

TEST_F(OplogApplierImplTxnTableTest, RetryableWriteThenMultiStatementTxnWriteOnSameSession) {
    const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin", "$cmd");
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    auto date = Date_t::now();
    auto uuid = [&] {
        return acquireCollForRead(_opCtx.get(), nss()).uuid();
    }();

    repl::OpTime retryableInsertOpTime(Timestamp(1, 0), 1);

    auto retryableInsertOp = makeOplogEntry(nss(),
                                            retryableInsertOpTime,
                                            repl::OpTypeEnum::kInsert,
                                            BSON("_id" << 1),
                                            boost::none,
                                            sessionInfo,
                                            date);

    repl::OpTime txnInsertOpTime(Timestamp(2, 0), 1);
    sessionInfo.setTxnNumber(4);

    auto txnInsertOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        txnInsertOpTime,
        cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << nss().ns_forTest() << "ui" << uuid << "o"
                                                << BSON("_id" << 2)))
                        << "partialTxn" << true),
        sessionId,
        *sessionInfo.getTxnNumber(),
        {StmtId(0)},
        OpTime());

    repl::OpTime txnCommitOpTime(Timestamp(3, 0), 1);
    auto txnCommitOp =
        makeCommandOplogEntryWithSessionInfoAndStmtIds(txnCommitOpTime,
                                                       cmdNss,
                                                       BSON("applyOps" << BSONArray()),
                                                       sessionId,
                                                       *sessionInfo.getTxnNumber(),
                                                       {StmtId(1)},
                                                       txnInsertOpTime);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(
        oplogApplier.applyOplogBatch(_opCtx.get(), {retryableInsertOp, txnInsertOp, txnCommitOp}));

    repl::checkTxnTable(_opCtx.get(),
                        *sessionInfo.getSessionId(),
                        *sessionInfo.getTxnNumber(),
                        txnCommitOpTime,
                        txnCommitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
}

TEST_F(OplogApplierImplTxnTableTest, MultiStatementTxnWriteThenRetryableWriteOnSameSession) {
    const NamespaceString cmdNss = NamespaceString::createNamespaceString_forTest("admin", "$cmd");
    const auto sessionId = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(sessionId);
    sessionInfo.setTxnNumber(3);
    auto date = Date_t::now();
    auto uuid = [&] {
        return acquireCollForRead(_opCtx.get(), nss()).uuid();
    }();

    repl::OpTime txnInsertOpTime(Timestamp(1, 0), 1);
    auto txnInsertOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
        txnInsertOpTime,
        cmdNss,
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                << "ns" << nss().ns_forTest() << "ui" << uuid << "o"
                                                << BSON("_id" << 2)))
                        << "partialTxn" << true),
        sessionId,
        *sessionInfo.getTxnNumber(),
        {StmtId(0)},
        OpTime());

    repl::OpTime txnCommitOpTime(Timestamp(2, 0), 1);
    auto txnCommitOp =
        makeCommandOplogEntryWithSessionInfoAndStmtIds(txnCommitOpTime,
                                                       cmdNss,
                                                       BSON("applyOps" << BSONArray()),
                                                       sessionId,
                                                       *sessionInfo.getTxnNumber(),
                                                       {StmtId(1)},
                                                       txnInsertOpTime);

    repl::OpTime retryableInsertOpTime(Timestamp(3, 0), 1);
    sessionInfo.setTxnNumber(4);

    auto retryableInsertOp = makeOplogEntry(nss(),
                                            retryableInsertOpTime,
                                            repl::OpTypeEnum::kInsert,
                                            BSON("_id" << 1),
                                            boost::none,
                                            sessionInfo,
                                            date);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(
        oplogApplier.applyOplogBatch(_opCtx.get(), {txnInsertOp, txnCommitOp, retryableInsertOp}));

    repl::checkTxnTable(_opCtx.get(),
                        *sessionInfo.getSessionId(),
                        *sessionInfo.getTxnNumber(),
                        retryableInsertOpTime,
                        retryableInsertOp.getWallClockTime(),
                        boost::none,
                        boost::none);
}


TEST_F(OplogApplierImplTxnTableTest, MultiApplyUpdatesTheTransactionTable) {
    NamespaceString ns0 = NamespaceString::createNamespaceString_forTest("test.0");
    NamespaceString ns1 = NamespaceString::createNamespaceString_forTest("test.1");
    NamespaceString ns2 = NamespaceString::createNamespaceString_forTest("test.2");
    NamespaceString ns3 = NamespaceString::createNamespaceString_forTest("test.3");

    DBDirectClient client(_opCtx.get());
    BSONObj result;
    ASSERT(client.runCommand(ns0.dbName(), BSON("create" << ns0.coll()), result));
    ASSERT(client.runCommand(ns1.dbName(), BSON("create" << ns1.coll()), result));
    ASSERT(client.runCommand(ns2.dbName(), BSON("create" << ns2.coll()), result));
    ASSERT(client.runCommand(ns3.dbName(), BSON("create" << ns3.coll()), result));
    auto uuid0 = [&] {
        return acquireCollForRead(_opCtx.get(), ns0).uuid();
    }();
    auto uuid1 = [&] {
        return acquireCollForRead(_opCtx.get(), ns1).uuid();
    }();
    auto uuid2 = [&] {
        return acquireCollForRead(_opCtx.get(), ns2).uuid();
    }();

    // Entries with a session id and a txnNumber update the transaction table.
    auto lsidSingle = makeLogicalSessionIdForTest();
    auto opSingle = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(1), 0), 1LL}, ns0, uuid0, BSON("_id" << 0), lsidSingle, 5LL, {0});

    // For entries with the same session, the entry with a larger txnNumber is saved.
    auto lsidDiffTxn = makeLogicalSessionIdForTest();
    auto opDiffTxnSmaller = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(2), 0), 1LL}, ns1, uuid1, BSON("_id" << 0), lsidDiffTxn, 10LL, {1});
    auto opDiffTxnLarger = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(3), 0), 1LL}, ns1, uuid1, BSON("_id" << 1), lsidDiffTxn, 20LL, {1});

    // For entries with the same session and txnNumber, the later optime is saved.
    auto lsidSameTxn = makeLogicalSessionIdForTest();
    auto opSameTxnLater = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(6), 0), 1LL}, ns2, uuid2, BSON("_id" << 0), lsidSameTxn, 30LL, {0});
    auto opSameTxnSooner = makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
        {Timestamp(Seconds(5), 0), 1LL}, ns2, uuid2, BSON("_id" << 1), lsidSameTxn, 30LL, {1});

    // Entries with a session id but no txnNumber do not lead to updates.
    auto lsidNoTxn = makeLogicalSessionIdForTest();
    OperationSessionInfo info;
    info.setSessionId(lsidNoTxn);
    auto opNoTxn = makeInsertDocumentOplogEntryWithSessionInfo(
        {Timestamp(Seconds(7), 0), 1LL}, ns3, BSON("_id" << 0), info);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(
        _opCtx.get(),
        {opSingle, opDiffTxnSmaller, opDiffTxnLarger, opSameTxnSooner, opSameTxnLater, opNoTxn}));

    // The txnNum and optime of the only write were saved.
    auto resultSingleDoc =
        client.findOne(NamespaceString::kSessionTransactionsTableNamespace,
                       BSON(SessionTxnRecord::kSessionIdFieldName << lsidSingle.toBSON()));
    ASSERT_TRUE(!resultSingleDoc.isEmpty());

    auto resultSingle =
        SessionTxnRecord::parse(resultSingleDoc, IDLParserContext("resultSingleDoc test"));

    ASSERT_EQ(resultSingle.getTxnNum(), 5LL);
    ASSERT_EQ(resultSingle.getLastWriteOpTime(), repl::OpTime(Timestamp(Seconds(1), 0), 1));

    // The txnNum and optime of the write with the larger txnNum were saved.
    auto resultDiffTxnDoc =
        client.findOne(NamespaceString::kSessionTransactionsTableNamespace,
                       BSON(SessionTxnRecord::kSessionIdFieldName << lsidDiffTxn.toBSON()));
    ASSERT_TRUE(!resultDiffTxnDoc.isEmpty());

    auto resultDiffTxn =
        SessionTxnRecord::parse(resultDiffTxnDoc, IDLParserContext("resultDiffTxnDoc test"));

    ASSERT_EQ(resultDiffTxn.getTxnNum(), 20LL);
    ASSERT_EQ(resultDiffTxn.getLastWriteOpTime(), repl::OpTime(Timestamp(Seconds(3), 0), 1));

    // The txnNum and optime of the write with the later optime were saved.
    auto resultSameTxnDoc =
        client.findOne(NamespaceString::kSessionTransactionsTableNamespace,
                       BSON(SessionTxnRecord::kSessionIdFieldName << lsidSameTxn.toBSON()));
    ASSERT_TRUE(!resultSameTxnDoc.isEmpty());

    auto resultSameTxn =
        SessionTxnRecord::parse(resultSameTxnDoc, IDLParserContext("resultSameTxnDoc test"));

    ASSERT_EQ(resultSameTxn.getTxnNum(), 30LL);
    ASSERT_EQ(resultSameTxn.getLastWriteOpTime(), repl::OpTime(Timestamp(Seconds(6), 0), 1));

    // There is no entry for the write with no txnNumber.
    auto resultNoTxn =
        client.findOne(NamespaceString::kSessionTransactionsTableNamespace,
                       BSON(SessionTxnRecord::kSessionIdFieldName << lsidNoTxn.toBSON()));
    ASSERT_TRUE(resultNoTxn.isEmpty());
}

TEST_F(OplogApplierImplTxnTableTest, SessionMigrationNoOpEntriesShouldUpdateTxnTable) {
    const auto insertLsid = makeLogicalSessionIdForTest();
    OperationSessionInfo insertSessionInfo;
    insertSessionInfo.setSessionId(insertLsid);
    insertSessionInfo.setTxnNumber(3);
    auto date = Date_t::now();

    auto innerOplog = makeOplogEntry(nss(),
                                     {Timestamp(10, 10), 1},
                                     repl::OpTypeEnum::kInsert,
                                     BSON("_id" << 1),
                                     boost::none,
                                     insertSessionInfo,
                                     date);

    auto outerInsertDate = Date_t::now();
    auto insertOplog = makeOplogEntryForMigrate(nss(),
                                                {Timestamp(40, 0), 1},
                                                repl::OpTypeEnum::kNoop,
                                                BSON("$sessionMigrateInfo" << 1),
                                                innerOplog.getEntry().toBSON(),
                                                insertSessionInfo,
                                                outerInsertDate);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {insertOplog}));

    checkTxnTable(insertSessionInfo, {Timestamp(40, 0), 1}, outerInsertDate);
}

TEST_F(OplogApplierImplTxnTableTest, PreImageNoOpEntriesShouldNotUpdateTxnTable) {
    const auto preImageLsid = makeLogicalSessionIdForTest();
    OperationSessionInfo preImageSessionInfo;
    preImageSessionInfo.setSessionId(preImageLsid);
    preImageSessionInfo.setTxnNumber(3);
    auto preImageDate = Date_t::now();

    auto preImageOplog = makeOplogEntryForMigrate(nss(),
                                                  {Timestamp(30, 0), 1},
                                                  repl::OpTypeEnum::kNoop,
                                                  BSON("_id" << 1),
                                                  boost::none,
                                                  preImageSessionInfo,
                                                  preImageDate);

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {preImageOplog}));

    ASSERT_FALSE(docExists(_opCtx.get(),
                           NamespaceString::kSessionTransactionsTableNamespace,
                           BSON(SessionTxnRecord::kSessionIdFieldName
                                << preImageSessionInfo.getSessionId()->toBSON())));
}

TEST_F(OplogApplierImplTxnTableTest, NonMigrateNoOpEntriesShouldNotUpdateTxnTable) {
    const auto lsid = makeLogicalSessionIdForTest();
    OperationSessionInfo sessionInfo;
    sessionInfo.setSessionId(lsid);
    sessionInfo.setTxnNumber(3);

    auto oplog = makeOplogEntry(nss(),
                                {Timestamp(30, 0), 1},
                                repl::OpTypeEnum::kNoop,
                                BSON("_id" << 1),
                                boost::none,
                                sessionInfo,
                                Date_t::now());

    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        nullptr,  // executor
        nullptr,  // oplogBuffer
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        workerPool.get());

    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {oplog}));

    ASSERT_FALSE(docExists(
        _opCtx.get(),
        NamespaceString::kSessionTransactionsTableNamespace,
        BSON(SessionTxnRecord::kSessionIdFieldName << sessionInfo.getSessionId()->toBSON())));
}

/**
 * Applier whose workers apply nothing and return 'workerStatus'.
 */
class FailingWorkerApplier : public OplogApplierImpl {
public:
    using OplogApplierImpl::OplogApplierImpl;

    Status applyOplogBatchPerWorker(OperationContext* opCtx,
                                    std::vector<ApplierOperation>& ops,
                                    WorkerMultikeyPathInfo& workerMultikeyPathInfo,
                                    bool isDataConsistent) override {
        return {ErrorCodes::InternalError, "fail the batch"};
    }
};

class SessionTableApplyTest : public OplogApplierImplTxnTableTest {
public:
    void setUp() override {
        OplogApplierImplTxnTableTest::setUp();
        setServerParameter("featureFlagAsyncSessionTablePersistence", true);
        _uuid = acquireCollForRead(_opCtx.get(), nss()).uuid();
    }

    static OplogApplier::Options makeOptions(OplogApplication::Mode mode) {
        return mode == OplogApplication::Mode::kSecondary
            ? OplogApplier::Options(mode, /*skipWritesToOplog=*/false)
            : OplogApplier::Options(mode);
    }

    StatusWith<OpTime> apply(OplogApplication::Mode mode, std::vector<OplogEntry> ops) {
        auto workerPool = makeReplWorkerPool();
        NoopOplogApplierObserver observer;
        OplogApplierImpl oplogApplier(nullptr,  // executor
                                      nullptr,  // oplogBuffer
                                      &observer,
                                      ReplicationCoordinator::get(_opCtx.get()),
                                      getConsistencyMarkers(),
                                      getStorageInterface(),
                                      makeOptions(mode),
                                      workerPool.get());
        return oplogApplier.applyOplogBatch(_opCtx.get(), std::move(ops));
    }

    OplogEntry retryableInsert(OpTime opTime, const LogicalSessionId& lsid, TxnNumber txnNum) {
        return makeInsertDocumentOplogEntryWithSessionInfoAndStmtIds(
            opTime, nss(), _uuid, BSON("_id" << _nextId++), lsid, txnNum, {StmtId(0)});
    }

    BSONObj insertOp() {
        return BSON("op" << "i"
                         << "ns" << nss().ns_forTest() << "ui" << _uuid << "o"
                         << BSON("_id" << _nextId++));
    }

    OplogEntry singleEntryTransaction(OpTime opTime,
                                      const LogicalSessionId& lsid,
                                      TxnNumber txnNum) {
        return makeCommandOplogEntryWithSessionInfoAndStmtIds(
            opTime,
            kAdminCmdNss,
            BSON("applyOps" << BSON_ARRAY(insertOp())),
            lsid,
            txnNum,
            {StmtId(0)},
            OpTime());
    }

    /**
     * An unprepared transaction of two entries: a partialTxn applyOps and the terminal applyOps.
     */
    std::vector<OplogEntry> transaction(OpTime first,
                                        OpTime terminal,
                                        const LogicalSessionId& lsid,
                                        TxnNumber txnNum) {
        auto partialOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            first,
            kAdminCmdNss,
            BSON("applyOps" << BSON_ARRAY(insertOp()) << "partialTxn" << true),
            lsid,
            txnNum,
            {StmtId(0)},
            OpTime());
        auto terminalOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            terminal,
            kAdminCmdNss,
            BSON("applyOps" << BSON_ARRAY(insertOp())),
            lsid,
            txnNum,
            {StmtId(1)},
            first);
        return {partialOp, terminalOp};
    }

    /**
     * A retryable write batched atomically into two applyOps entries.
     */
    std::vector<OplogEntry> atomicBatch(OpTime first,
                                        OpTime terminal,
                                        const LogicalSessionId& lsid,
                                        TxnNumber txnNum) {
        auto partialOp =
            addMultiOpType(makeCommandOplogEntryWithSessionInfoAndStmtIds(
                               first,
                               kAdminCmdNss,
                               BSON("applyOps" << BSON_ARRAY(insertOp()) << "partialTxn" << true),
                               lsid,
                               txnNum,
                               {StmtId(0)},
                               OpTime()),
                           MultiOplogEntryType::kApplyOpsAppliedAtomically);
        auto terminalOp =
            addMultiOpType(makeCommandOplogEntryWithSessionInfoAndStmtIds(
                               terminal,
                               kAdminCmdNss,
                               BSON("applyOps" << BSON_ARRAY(insertOp()) << "count" << 2LL),
                               lsid,
                               txnNum,
                               {},
                               first),
                           MultiOplogEntryType::kApplyOpsAppliedAtomically);
        return {partialOp, terminalOp};
    }

    const SessionTable& table_forTest() {
        return SessionTableManager::get(_opCtx->getServiceContext())->table();
    }

    // The session's entry, which must exist.
    SessionTable::Record entry(const LogicalSessionId& lsid) {
        auto record = table_forTest().get(lsid);
        ASSERT_TRUE(record) << lsid.toBSON();
        return record;
    }

    /**
     * Asserts that the session table holds exactly the config.transactions rows. A row written as
     * a delta keeps its old field order, so fields are compared unordered.
     */
    void assertTableMatchesTransactionsCollection() {
        DBDirectClient client(_opCtx.get());
        auto cursor =
            client.find(FindCommandRequest{NamespaceString::kSessionTransactionsTableNamespace});
        int64_t rows = 0;
        while (cursor->more()) {
            const auto row = cursor->next().getOwned();
            ++rows;
            const auto lsid =
                SessionTxnRecord::parse(row, IDLParserContext("SessionTableApplyTest"))
                    .getSessionId();
            const auto entry = table_forTest().get(lsid);
            ASSERT_TRUE(entry) << row.toString();
            ASSERT_BSONOBJ_EQ_UNORDERED(row, entry->toBSON());
        }
        ASSERT_EQ(rows, table_forTest().getNumEntries());
    }

    /**
     * Applies, in one batch, retryable writes on A (txnNumber 3, then 4) and B, an atomically
     * batched retryable write on C, and a two-entry unprepared transaction on D.
     */
    void applyWritesAndTransactionAndCheck() {
        const auto lsidA = makeLogicalSessionIdForTest();
        const auto lsidB = makeLogicalSessionIdForTest();
        const auto lsidC = makeLogicalSessionIdForTest();
        const auto lsidD = makeLogicalSessionIdForTest();

        std::vector<OplogEntry> ops{retryableInsert({Timestamp(1, 1), 1}, lsidA, 3),
                                    retryableInsert({Timestamp(2, 1), 1}, lsidB, 5),
                                    retryableInsert({Timestamp(3, 1), 1}, lsidA, 4)};
        for (auto&& op : atomicBatch({Timestamp(4, 1), 1}, {Timestamp(5, 1), 1}, lsidC, 6)) {
            ops.push_back(op);
        }
        for (auto&& op : transaction({Timestamp(6, 1), 1}, {Timestamp(7, 1), 1}, lsidD, 7)) {
            ops.push_back(op);
        }

        ASSERT_OK(apply(OplogApplication::Mode::kSecondary, std::move(ops)));

        ASSERT_EQ(4, table_forTest().getNumEntries());
        ASSERT_EQ(4, entry(lsidA)->getTxnNum());
        ASSERT_EQ(OpTime(Timestamp(3, 1), 1), entry(lsidA)->getLastWriteOpTime());
        ASSERT_EQ(5, entry(lsidB)->getTxnNum());
        ASSERT_EQ(OpTime(Timestamp(5, 1), 1), entry(lsidC)->getLastWriteOpTime());
        ASSERT_FALSE(entry(lsidC)->getState());
        ASSERT_EQ(OpTime(Timestamp(7, 1), 1), entry(lsidD)->getLastWriteOpTime());
        ASSERT_TRUE(entry(lsidD)->getState() == DurableTxnStateEnum::kCommitted);
        assertTableMatchesTransactionsCollection();
    }

    /**
     * Applies a prepared transaction in three batches, the first entry, the prepare (not the
     * first entry), then the commit, and checks the entry and the rows after each.
     */
    void applyPreparedChainAndCheck() {
        const auto lsid = makeLogicalSessionIdForTest();
        const OpTime firstOpTime(Timestamp(1, 1), 1);
        const OpTime prepareOpTime(Timestamp(2, 1), 1);
        const OpTime resolveOpTime(Timestamp(3, 1), 1);
        const TxnNumber txnNum = 5;
        auto firstOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            firstOpTime,
            kAdminCmdNss,
            BSON("applyOps" << BSON_ARRAY(insertOp()) << "partialTxn" << true),
            lsid,
            txnNum,
            {StmtId(0)},
            OpTime());
        auto prepareOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            prepareOpTime,
            kAdminCmdNss,
            BSON("applyOps" << BSON_ARRAY(insertOp()) << "prepare" << true),
            lsid,
            txnNum,
            {StmtId(1)},
            firstOpTime);
        auto resolveOp = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            resolveOpTime,
            kAdminCmdNss,
            BSON("commitTransaction" << 1 << "commitTimestamp" << resolveOpTime.getTimestamp()),
            lsid,
            txnNum,
            {StmtId(2)},
            prepareOpTime);

        // The prepare and the commit read the earlier entries from the oplog.
        getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), firstOpTime.getTimestamp(), true);
        ASSERT_OK(apply(OplogApplication::Mode::kSecondary, {firstOp}));
        ASSERT_TRUE(entry(lsid)->getState() == DurableTxnStateEnum::kInProgress);
        assertTableMatchesTransactionsCollection();

        getStorageInterface()->oplogDiskLocRegister(
            _opCtx.get(), prepareOpTime.getTimestamp(), true);
        ASSERT_OK(apply(OplogApplication::Mode::kSecondary, {prepareOp}));
        const auto prepared = entry(lsid);
        ASSERT_TRUE(prepared->getState() == DurableTxnStateEnum::kPrepared);
        ASSERT_EQ(prepareOpTime, prepared->getLastWriteOpTime());
        ASSERT_EQ(firstOpTime, prepared->getStartOpTime());
        ASSERT_TRUE(prepared->getAffectedNamespaces());
        ASSERT_EQ(1U, prepared->getAffectedNamespaces()->size());
        ASSERT_TRUE(nss() == prepared->getAffectedNamespaces()->front());
        ASSERT_EQ(1U, table_forTest().getOpenTransactions().size());
        assertTableMatchesTransactionsCollection();

        getStorageInterface()->oplogDiskLocRegister(
            _opCtx.get(), resolveOpTime.getTimestamp(), true);
        ASSERT_OK(apply(OplogApplication::Mode::kSecondary, {resolveOp}));
        const auto resolved = entry(lsid);
        ASSERT_TRUE(resolved->getState() == DurableTxnStateEnum::kCommitted);
        ASSERT_EQ(resolveOpTime, resolved->getLastWriteOpTime());
        ASSERT_FALSE(resolved->getStartOpTime());
        ASSERT_TRUE(table_forTest().getOpenTransactions().empty());
        assertTableMatchesTransactionsCollection();
    }

    const NamespaceString kAdminCmdNss =
        NamespaceString::createNamespaceString_forTest("admin", "$cmd");

private:
    UUID _uuid = UUID::gen();
    int _nextId = 0;
};

/**
 * Supports the precise checkpoints that make a secondary's prepare record its affected namespaces.
 */
class PreciseCheckpointPersistenceProvider : public rss::AttachedPersistenceProvider {
public:
    bool supportsPreservingPreparedTxnInPreciseCheckpoints() const override {
        return true;
    }
};

class SessionTablePreparedApplyTest : public SessionTableApplyTest {
protected:
    Options makeServiceContextOptions() override {
        return SessionTableApplyTest::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<PreciseCheckpointPersistenceProvider>());
    }
};

TEST_F(SessionTableApplyTest, SecondaryInstallsRetryableWritesAndTransactions) {
    applyWritesAndTransactionAndCheck();
}

TEST_F(SessionTablePreparedApplyTest, SecondaryInstallsPreparedChainAcrossBatches) {
    applyPreparedChainAndCheck();
}

TEST_F(SessionTableApplyTest, FailedBatchInstallsNothing) {
    auto workerPool = makeReplWorkerPool();
    NoopOplogApplierObserver observer;
    FailingWorkerApplier oplogApplier(nullptr,  // executor
                                      nullptr,  // oplogBuffer
                                      &observer,
                                      ReplicationCoordinator::get(_opCtx.get()),
                                      getConsistencyMarkers(),
                                      getStorageInterface(),
                                      makeOptions(OplogApplication::Mode::kSecondary),
                                      workerPool.get());

    const auto status =
        oplogApplier
            .applyOplogBatch(
                _opCtx.get(),
                {retryableInsert({Timestamp(1, 1), 1}, makeLogicalSessionIdForTest(), 3),
                 retryableInsert({Timestamp(2, 1), 1}, makeLogicalSessionIdForTest(), 3)})
            .getStatus();
    ASSERT_EQ(ErrorCodes::InternalError, status);
    ASSERT_EQ(0, table_forTest().getNumEntries());
}

TEST_F(SessionTableApplyTest, FlagOffInstallsNothing) {
    unittest::ServerParameterGuard flag("featureFlagAsyncSessionTablePersistence", false);
    const auto lsid = makeLogicalSessionIdForTest();

    ASSERT_OK(apply(OplogApplication::Mode::kSecondary,
                    {retryableInsert({Timestamp(1, 1), 1}, lsid, 3)}));

    ASSERT_EQ(0, table_forTest().getNumEntries());
    ASSERT_TRUE(docExists(_opCtx.get(),
                          NamespaceString::kSessionTransactionsTableNamespace,
                          BSON(SessionTxnRecord::kSessionIdFieldName << lsid.toBSON())));
}

/**
 * Calls 'onAdvance' with the new lastApplied before advancing it.
 */
class AdvanceObservingReplCoord : public ReplicationCoordinatorMock {
public:
    using ReplicationCoordinatorMock::ReplicationCoordinatorMock;

    void setMyLastAppliedOpTimeAndWallTimeForward(
        const OpTimeAndWallTime& opTimeAndWallTime) override {
        if (onAdvance) {
            onAdvance(opTimeAndWallTime.opTime);
        }
        ReplicationCoordinatorMock::setMyLastAppliedOpTimeAndWallTimeForward(opTimeAndWallTime);
    }

    std::function<void(const OpTime&)> onAdvance;
};

/**
 * Drives the steady-state run loop, one entry per batch, and snapshots the watched sessions'
 * entries each time lastApplied advances.
 */
class SessionTableRunLoopTest : public SessionTableApplyTest {
protected:
    struct Advance {
        OpTime opTime;
        std::vector<SessionTable::Record> entries;
    };

    std::unique_ptr<ReplicationCoordinator> makeReplCoord(ServiceContext* service) override {
        auto replCoord = std::make_unique<AdvanceObservingReplCoord>(service);
        _replCoord = replCoord.get();
        return replCoord;
    }

    void setUp() override {
        SessionTableApplyTest::setUp();
        // Synthetic optimes bypass the oplog writer, so allDurable can move backwards.
        _replCoord->setUpdateCommittedSnapshot(false);
        setServerParameter("replBatchLimitOperations", 1);

        ThreadPool::Options options;
        options.poolName = "SessionTableRunLoopTest";
        options.maxThreads = 1;
        options.onCreateThread = [](const std::string& threadName) {
            Client::initThread(threadName, getGlobalServiceContext()->getService());
        };
        _executor = executor::ThreadPoolTaskExecutor::create(
            std::make_unique<ThreadPool>(options),
            std::make_unique<executor::NetworkInterfaceMock>());
        _executor->startup();
        _buffer.startup(_opCtx.get());
    }

    void tearDown() override {
        _executor->shutdown();
        _executor->join();
        SessionTableApplyTest::tearDown();
    }

    // Runs the loop over 'ops' until the buffer is drained, and returns every advance.
    std::vector<Advance> runLoop(const std::vector<OplogEntry>& ops,
                                 const std::vector<LogicalSessionId>& watched) {
        std::vector<Advance> advances;
        _replCoord->onAdvance = [&](const OpTime& opTime) {
            Advance advance{opTime, {}};
            for (const auto& lsid : watched) {
                advance.entries.push_back(table_forTest().get(lsid));
            }
            advances.push_back(std::move(advance));
        };
        ON_BLOCK_EXIT([&] { _replCoord->onAdvance = nullptr; });

        std::vector<BSONObj> docs;
        for (const auto& op : ops) {
            docs.push_back(op.getEntry().toBSON());
        }
        _buffer.push(_opCtx.get(), docs.begin(), docs.end());

        auto workerPool = makeReplWorkerPool();
        NoopOplogApplierObserver observer;
        OplogApplierImpl oplogApplier(_executor.get(),
                                      &_buffer,
                                      &observer,
                                      _replCoord,
                                      getConsistencyMarkers(),
                                      getStorageInterface(),
                                      makeOptions(OplogApplication::Mode::kSecondary),
                                      workerPool.get());
        auto finished = oplogApplier.startup();
        // The batcher drains the buffer before it stops the loop.
        oplogApplier.shutdown();
        finished.get();
        ASSERT_TRUE(_buffer.isEmpty());
        return advances;
    }

    AdvanceObservingReplCoord* _replCoord = nullptr;
    std::shared_ptr<executor::ThreadPoolTaskExecutor> _executor;
    OplogBufferMock _buffer;
};

TEST_F(SessionTableRunLoopTest, InstallsEachBatchBeforeLastAppliedAdvances) {
    const auto lsidA = makeLogicalSessionIdForTest();
    const auto lsidB = makeLogicalSessionIdForTest();
    const std::vector<OplogEntry> ops{retryableInsert({Timestamp(1, 1), 1}, lsidA, 1),
                                      retryableInsert({Timestamp(2, 1), 1}, lsidA, 2),
                                      singleEntryTransaction({Timestamp(3, 1), 1}, lsidB, 1)};

    const auto advances = runLoop(ops, {lsidA, lsidB});

    ASSERT_EQ(3U, advances.size());
    for (size_t i = 0; i < advances.size(); ++i) {
        ASSERT_EQ(ops[i].getOpTime(), advances[i].opTime);
    }
    // At each advance to T, the entry written at T is already installed.
    ASSERT_TRUE(advances[0].entries[0]);
    ASSERT_EQ(1, advances[0].entries[0]->getTxnNum());
    ASSERT_EQ(ops[0].getOpTime(), advances[0].entries[0]->getLastWriteOpTime());
    ASSERT_FALSE(advances[0].entries[1]);

    ASSERT_TRUE(advances[1].entries[0]);
    ASSERT_EQ(2, advances[1].entries[0]->getTxnNum());
    ASSERT_EQ(ops[1].getOpTime(), advances[1].entries[0]->getLastWriteOpTime());
    ASSERT_FALSE(advances[1].entries[1]);

    ASSERT_TRUE(advances[2].entries[0]);
    ASSERT_EQ(ops[1].getOpTime(), advances[2].entries[0]->getLastWriteOpTime());
    ASSERT_TRUE(advances[2].entries[1]);
    ASSERT_EQ(ops[2].getOpTime(), advances[2].entries[1]->getLastWriteOpTime());
    ASSERT_TRUE(advances[2].entries[1]->getState() == DurableTxnStateEnum::kCommitted);
    assertTableMatchesTransactionsCollection();
}

TEST_F(IdempotencyTest, UpdateTwoFields) {
    ASSERT_OK(
        ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_RECOVERING));

    ASSERT_OK(runOpInitialSync(createCollection(kUuid)));
    ASSERT_OK(runOpInitialSync(insert(fromjson("{_id: 1, y: [0]}"))));
    auto updateOp1 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(
                                BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 1}"))));
    auto updateOp2 =
        update(1,
               update_oplog_entry::makeDeltaOplogEntry(
                   BSON(doc_diff::kUpdateSectionFieldName << fromjson("{x: 2, 'y.0': 2}"))));
    auto updateOp3 = update(1,
                            update_oplog_entry::makeDeltaOplogEntry(
                                BSON(doc_diff::kUpdateSectionFieldName << fromjson("{y: 3}"))));

    auto ops = {updateOp1, updateOp2, updateOp3};
    testOpsAreIdempotent(ops);
}

typedef SetSteadyStateConstraints<IdempotencyTest, false>
    IdempotencyTestDisableSteadyStateConstraints;
typedef SetSteadyStateConstraints<IdempotencyTest, true>
    IdempotencyTestEnableSteadyStateConstraints;

TEST_F(IdempotencyTestDisableSteadyStateConstraints, AcceptableErrorsRecordedInSteadyStateMode) {
    // Create a BSON "collMod" command.
    auto collModCmd = BSON("collMod" << _nss.coll());

    // Create a "collMod" oplog entry.
    auto collModOp =
        makeCommandOplogEntry(nextOpTime(), _nss, collModCmd, /*object2=*/boost::none, UUID::gen());

    // Ensure that NamespaceNotFound is "acceptable" but counted.
    int prevAcceptableError = replOpCounters().acceptableErrorsInCommand->value();
    ASSERT_OK(runOpSteadyState(collModOp));

    auto postAcceptableError = replOpCounters().acceptableErrorsInCommand->value();
    ASSERT_EQ(1, postAcceptableError - prevAcceptableError);

    ASSERT_EQ(postAcceptableError,
              replOpCounters()
                  .getObj()
                  .getObjectField("constraintsRelaxed")
                  .getField("acceptableErrorInCommand")
                  .Long());
}

TEST_F(IdempotencyTestEnableSteadyStateConstraints,
       AcceptableErrorsNotAcceptableInSteadyStateMode) {
    // Create a BSON "collMod" command.
    auto collModCmd = BSON("collMod" << _nss.coll());

    // Create a "collMod" oplog entry.
    auto collModOp =
        makeCommandOplogEntry(nextOpTime(), _nss, collModCmd, /*object2=*/boost::none, UUID::gen());

    // Ensure that NamespaceNotFound is returned.
    ASSERT_EQUALS(ErrorCodes::NamespaceNotFound, runOpSteadyState(collModOp));
}

class IdempotencyTestTxns : public IdempotencyTest {};

// Document used by transaction idempotency tests.
const BSONObj doc = fromjson("{_id: 1}");
const BSONObj doc2 = fromjson("{_id: 2}");

TEST_F(IdempotencyTestTxns, CommitUnpreparedTransaction) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto commitOp = commitUnprepared(
        lsid, txnNum, StmtId(0), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, CommitUnpreparedTransactionDataPartiallyApplied) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    NamespaceString nss2 = NamespaceString::createNamespaceString_forTest("test.coll2");
    auto uuid2 = createCollectionWithUuid(_opCtx.get(), nss2);

    auto commitOp = commitUnprepared(lsid,
                                     txnNum,
                                     StmtId(0),
                                     BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)
                                                << makeInsertApplyOpsEntry(nss2, uuid2, doc)));

    // Manually insert one of the documents so that the data will partially reflect the transaction
    // when the commitTransaction oplog entry is applied during initial sync.
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(),
                                                    _nss,
                                                    {doc, commitOp.getOpTime().getTimestamp()},
                                                    commitOp.getOpTime().getTerm()));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_FALSE(docExists(_opCtx.get(), nss2, doc));

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), nss2, doc));
}

TEST_F(IdempotencyTestTxns, CommitPreparedTransaction) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto prepareOp =
        prepare(lsid, txnNum, StmtId(0), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));

    auto commitOp = commitPrepared(lsid, txnNum, StmtId(1), prepareOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({prepareOp, commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, CommitPreparedTransactionDataPartiallyApplied) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    NamespaceString nss2 = NamespaceString::createNamespaceString_forTest("test.coll2");
    auto uuid2 = createCollectionWithUuid(_opCtx.get(), nss2);

    auto prepareOp = prepare(lsid,
                             txnNum,
                             StmtId(0),
                             BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)
                                        << makeInsertApplyOpsEntry(nss2, uuid2, doc)));

    auto commitOp = commitPrepared(lsid, txnNum, StmtId(1), prepareOp.getOpTime());

    // Manually insert one of the documents so that the data will partially reflect the transaction
    // when the commitTransaction oplog entry is applied during initial sync.
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(),
                                                    _nss,
                                                    {doc, commitOp.getOpTime().getTimestamp()},
                                                    commitOp.getOpTime().getTerm()));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_FALSE(docExists(_opCtx.get(), nss2, doc));

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({prepareOp, commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), nss2, doc));
}

TEST_F(IdempotencyTestTxns, AbortPreparedTransaction) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto prepareOp =
        prepare(lsid, txnNum, StmtId(0), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto abortOp = abortPrepared(lsid, txnNum, StmtId(1), prepareOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({prepareOp, abortOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        abortOp.getOpTime(),
                        abortOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kAborted);
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, SinglePartialTxnOp) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp});
    auto expectedStartOpTime = partialOp.getOpTime();
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        partialOp.getOpTime(),
                        partialOp.getWallClockTime(),
                        expectedStartOpTime,
                        DurableTxnStateEnum::kInProgress);

    // Document should not be visible yet.
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, MultiplePartialTxnOps) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp1 = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto partialOp2 = partialTxn(lsid,
                                 txnNum,
                                 StmtId(1),
                                 partialOp1.getOpTime(),
                                 BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)));
    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp1, partialOp2});
    auto expectedStartOpTime = partialOp1.getOpTime();
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        partialOp1.getOpTime(),
                        partialOp1.getWallClockTime(),
                        expectedStartOpTime,
                        DurableTxnStateEnum::kInProgress);
    // Document should not be visible yet.
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, CommitUnpreparedTransactionWithPartialTxnOps) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));

    auto commitOp = commitUnprepared(lsid,
                                     txnNum,
                                     StmtId(1),
                                     BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)),
                                     partialOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, CommitTwoUnpreparedTransactionsWithPartialTxnOpsAtOnce) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum1(1);
    TxnNumber txnNum2(2);

    auto partialOp1 = partialTxn(
        lsid, txnNum1, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto commitOp1 =
        commitUnprepared(lsid, txnNum1, StmtId(1), BSONArray(), partialOp1.getOpTime());

    // The second transaction (with a different transaction number) in the same session.
    auto partialOp2 = partialTxn(
        lsid, txnNum2, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)));
    auto commitOp2 =
        commitUnprepared(lsid, txnNum2, StmtId(1), BSONArray(), partialOp2.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    // This also tests that we clear the partialTxnList for the session after applying the commit of
    // the first transaction. Otherwise, saving operations from the second transaction to the same
    // partialTxnList as the first transaction will trigger an invariant because of the mismatching
    // transaction numbers.
    testOpsAreIdempotent({partialOp1, commitOp1, partialOp2, commitOp2});

    // The transaction table should only contain the second transaction of the session.
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum2,
                        commitOp2.getOpTime(),
                        commitOp2.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, CommitAndAbortTwoTransactionsWithPartialTxnOpsAtOnce) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum1(1);
    TxnNumber txnNum2(2);

    auto partialOp1 = partialTxn(
        lsid, txnNum1, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto abortOp1 = abortPrepared(lsid, txnNum1, StmtId(1), partialOp1.getOpTime());

    // The second transaction (with a different transaction number) in the same session.
    auto partialOp2 = partialTxn(
        lsid, txnNum2, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)));
    auto commitOp2 =
        commitUnprepared(lsid, txnNum2, StmtId(1), BSONArray(), partialOp2.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    // This also tests that we clear the partialTxnList for the session after applying the abort of
    // the first transaction. Otherwise, saving operations from the second transaction to the same
    // partialTxnList as the first transaction will trigger an invariant because of the mismatching
    // transaction numbers.
    testOpsAreIdempotent({partialOp1, abortOp1, partialOp2, commitOp2});

    // The transaction table should only contain the second transaction of the session.
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum2,
                        commitOp2.getOpTime(),
                        commitOp2.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, CommitUnpreparedTransactionWithPartialTxnOpsAndDataPartiallyApplied) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));

    auto commitOp = commitUnprepared(lsid,
                                     txnNum,
                                     StmtId(1),
                                     BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)),
                                     partialOp.getOpTime());

    // Manually insert the first document so that the data will partially reflect the transaction
    // when the commitTransaction oplog entry is applied during initial sync. This simulates the
    // case where the transaction committed on the sync source at a point during the initial sync,
    // such that we cloned 'doc' but missed 'doc2'.
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(),
                                                    _nss,
                                                    {doc, commitOp.getOpTime().getTimestamp()},
                                                    commitOp.getOpTime().getTerm()));

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, PrepareTransactionWithPartialTxnOps) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto prepareOp = prepare(lsid,
                             txnNum,
                             StmtId(1),
                             BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)),
                             partialOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, prepareOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        prepareOp.getOpTime(),
                        prepareOp.getWallClockTime(),
                        partialOp.getOpTime(),
                        DurableTxnStateEnum::kPrepared);
    // Document should not be visible yet.
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, EmptyPrepareTransaction) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    // It is possible to have an empty prepare oplog entry.
    auto prepareOp = prepare(lsid, txnNum, StmtId(1), BSONArray(), OpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({prepareOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        prepareOp.getOpTime(),
                        prepareOp.getWallClockTime(),
                        prepareOp.getOpTime(),
                        DurableTxnStateEnum::kPrepared);
}

TEST_F(IdempotencyTestTxns, CommitPreparedTransactionWithPartialTxnOps) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto prepareOp = prepare(lsid,
                             txnNum,
                             StmtId(1),
                             BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)),
                             partialOp.getOpTime());
    auto commitOp = commitPrepared(lsid, txnNum, StmtId(2), prepareOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, prepareOp, commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, CommitTwoPreparedTransactionsWithPartialTxnOpsAtOnce) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum1(1);
    TxnNumber txnNum2(2);

    auto partialOp1 = partialTxn(
        lsid, txnNum1, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto prepareOp1 = prepare(lsid, txnNum1, StmtId(1), BSONArray(), partialOp1.getOpTime());
    auto commitOp1 = commitPrepared(lsid, txnNum1, StmtId(2), prepareOp1.getOpTime());

    // The second transaction (with a different transaction number) in the same session.
    auto partialOp2 = partialTxn(
        lsid, txnNum2, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)));
    auto prepareOp2 = prepare(lsid, txnNum2, StmtId(1), BSONArray(), partialOp2.getOpTime());
    auto commitOp2 = commitPrepared(lsid, txnNum2, StmtId(2), prepareOp2.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    // This also tests that we clear the partialTxnList for the session after applying the commit of
    // the first prepared transaction. Otherwise, saving operations from the second transaction to
    // the same partialTxnList as the first transaction will trigger an invariant because of the
    // mismatching transaction numbers.
    testOpsAreIdempotent({partialOp1, prepareOp1, commitOp1, partialOp2, prepareOp2, commitOp2});

    // The transaction table should only contain the second transaction of the session.
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum2,
                        commitOp2.getOpTime(),
                        commitOp2.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, CommitPreparedTransactionWithPartialTxnOpsAndDataPartiallyApplied) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto prepareOp = prepare(lsid,
                             txnNum,
                             StmtId(1),
                             BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)),
                             partialOp.getOpTime());
    auto commitOp = commitPrepared(lsid, txnNum, StmtId(2), prepareOp.getOpTime());

    // Manually insert the first document so that the data will partially reflect the transaction
    // when the commitTransaction oplog entry is applied during initial sync. This simulates the
    // case where the transaction committed on the sync source at a point during the initial sync,
    // such that we cloned 'doc' but missed 'doc2'.
    ASSERT_OK(getStorageInterface()->insertDocument(_opCtx.get(),
                                                    _nss,
                                                    {doc, commitOp.getOpTime().getTimestamp()},
                                                    commitOp.getOpTime().getTerm()));

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, prepareOp, commitOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        commitOp.getOpTime(),
                        commitOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kCommitted);
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_TRUE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, AbortPreparedTransactionWithPartialTxnOps) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto prepareOp = prepare(lsid,
                             txnNum,
                             StmtId(1),
                             BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc2)),
                             partialOp.getOpTime());
    auto abortOp = abortPrepared(lsid, txnNum, StmtId(2), prepareOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, prepareOp, abortOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        abortOp.getOpTime(),
                        abortOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kAborted);
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc2));
}

TEST_F(IdempotencyTestTxns, AbortInProgressTransaction) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    auto uuid = createCollectionWithUuid(_opCtx.get(), _nss);
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto partialOp = partialTxn(
        lsid, txnNum, StmtId(0), OpTime(), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)));
    auto abortOp = abortPrepared(lsid, txnNum, StmtId(1), partialOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({partialOp, abortOp});
    repl::checkTxnTable(_opCtx.get(),
                        lsid,
                        txnNum,
                        abortOp.getOpTime(),
                        abortOp.getWallClockTime(),
                        boost::none,
                        DurableTxnStateEnum::kAborted);
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, CommitUnpreparedTransactionIgnoresNamespaceNotFoundErrors) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);

    // Instead of creating a collection, we generate an arbitrary UUID to use for the operations
    // below. This simulates the case where, during initial sync, a document D was inserted into a
    // collection C on the sync source and then collection C was dropped, after we started fetching
    // oplog entries but before we started collection cloning. In this case, we would not clone
    // collection C, but when we try to apply the insertion of document D after collection cloning
    // has finished, the collection would not exist since we never created it. It is acceptable to
    // ignore the NamespaceNotFound error in this case since we know the collection will be dropped
    // later on.
    auto uuid = UUID::gen();
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto commitOp = commitUnprepared(
        lsid, txnNum, StmtId(1), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)), OpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));

    testOpsAreIdempotent({commitOp});

    // The op should have thrown a NamespaceNotFound error, which should have been ignored, so the
    // operation has no effect.
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
}

TEST_F(IdempotencyTestTxns, CommitPreparedTransactionIgnoresNamespaceNotFoundErrors) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);

    // Instead of creating a collection, we generate an arbitrary UUID to use for the operations
    // below. This simulates the case where, during initial sync, a document D was inserted into a
    // collection C on the sync source and then collection C was dropped, after we started fetching
    // oplog entries but before we started collection cloning. In this case, we would not clone
    // collection C, but when we try to apply the insertion of document D after collection cloning
    // has finished, the collection would not exist since we never created it. It is acceptable to
    // ignore the NamespaceNotFound error in this case since we know the collection will be dropped
    // later on.
    auto uuid = UUID::gen();
    auto lsid = makeLogicalSessionId(_opCtx.get());
    TxnNumber txnNum(0);

    auto prepareOp = prepare(
        lsid, txnNum, StmtId(0), BSON_ARRAY(makeInsertApplyOpsEntry(_nss, uuid, doc)), OpTime());
    auto commitOp = commitPrepared(lsid, txnNum, StmtId(1), prepareOp.getOpTime());

    ASSERT_OK(ReplicationCoordinator::get(getGlobalServiceContext())
                  ->setFollowerMode(MemberState::RS_RECOVERING));
    testOpsAreIdempotent({prepareOp, commitOp});

    // The op should have thrown a NamespaceNotFound error, which should have been ignored, so the
    // operation has no effect.
    ASSERT_FALSE(docExists(_opCtx.get(), _nss, doc));
}

class PreparedTxnSplitTest : public OplogApplierImplTest {
public:
    PreparedTxnSplitTest()
        : _nss(NamespaceString::createNamespaceString_forTest("test.prepTxnSplit")),
          _cmdNss(NamespaceString::createNamespaceString_forTest("admin.$cmd")),
          _uuid(UUID::gen()),
          _txnNum1(1),
          _txnNum2(2) {}

protected:
    using WriterVectors = std::vector<std::vector<ApplierOperation>>;

    void setUp() override {
        OplogApplierImplTest::setUp();

        _lsid1 = makeLogicalSessionId(_opCtx.get());
        _lsid2 = makeLogicalSessionId(_opCtx.get());

        NoopOplogApplierObserver observer;
        _workerPool = makeReplWorkerPool();
        _applier = std::make_unique<TrackOpsAppliedApplier>(
            nullptr,  // executor
            nullptr,  // oplogBuffer
            &observer,
            ReplicationCoordinator::get(_opCtx.get()),
            getConsistencyMarkers(),
            getStorageInterface(),
            repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
            _workerPool.get());
    }

    auto makePrepareOplogEntry(const std::vector<BSONObj>& docs,
                               const OpTime opTime,
                               const LogicalSessionId& lsid,
                               TxnNumber txnNumber) {
        BSONArrayBuilder arrBuilder;
        arrBuilder.append(docs.begin(), docs.end());
        auto command = BSON("applyOps" << arrBuilder.arr() << "prepare" << true);

        return makeCommandOplogEntryWithSessionInfoAndStmtIds(
            opTime, _cmdNss, command, lsid, TxnNumber(txnNumber), {StmtId(0)}, OpTime());
    }

    auto makeCommitOplogEntry(const OpTime opTime,
                              const Timestamp commitTs,
                              const LogicalSessionId& lsid,
                              TxnNumber txnNumber,
                              const OpTime prevOpTime) {
        auto command = BSON("commitTransaction" << 1 << "commitTimestamp" << commitTs);

        return makeCommandOplogEntryWithSessionInfoAndStmtIds(
            opTime, _cmdNss, command, lsid, TxnNumber(txnNumber), {StmtId(0)}, prevOpTime);
    }

    auto makeAbortOplogEntry(const OpTime opTime,
                             const LogicalSessionId& lsid,
                             TxnNumber txnNumber,
                             const OpTime prevOpTime) {
        auto command = BSON("abortTransaction" << 1);

        return makeCommandOplogEntryWithSessionInfoAndStmtIds(
            opTime, _cmdNss, command, lsid, TxnNumber(txnNumber), {StmtId(0)}, prevOpTime);
    }

    int filterConfigTransactionsEntriesFromWriterVectors(WriterVectors& writerVectors) {
        int txnTableOps = 0;
        for (auto& vector : writerVectors) {
            for (auto it = vector.begin(); it != vector.end();) {
                if ((*it)->getNss() == NamespaceString::kSessionTransactionsTableNamespace) {
                    txnTableOps++;
                    it = vector.erase(it);
                } else {
                    ++it;
                }
            }
        }
        return txnTableOps;
    }

    int filterTopLevelTxnEntriesFromWriterVectors(WriterVectors& writerVectors) {
        int topLevelTxnOps = 0;
        for (auto& vector : writerVectors) {
            for (auto it = vector.begin(); it != vector.end();) {
                if ((*it).instruction == ApplicationInstruction::applyTopLevelPreparedTxnOp) {
                    topLevelTxnOps++;
                    it = vector.erase(it);
                } else {
                    ++it;
                }
            }
        }
        return topLevelTxnOps;
    }

    int getDocumentIdFromOp(const OplogEntry* op) {
        switch (op->getOpType()) {
            case OpTypeEnum::kInsert:
            case OpTypeEnum::kDelete:
                return op->getObject()["_id"].Int();
            case OpTypeEnum::kUpdate:
                return (*op->getObject2())["_id"].Int();
            default:
                MONGO_UNREACHABLE
        }
    }

protected:
    std::unique_ptr<TrackOpsAppliedApplier> _applier;
    std::unique_ptr<ThreadPool> _workerPool;
    NamespaceString _nss;
    NamespaceString _cmdNss;
    boost::optional<UUID> _uuid;
    LogicalSessionId _lsid1;
    LogicalSessionId _lsid2;
    TxnNumber _txnNum1;
    TxnNumber _txnNum2;
};

TEST_F(PreparedTxnSplitTest, MultiplePrepareTxnsInSameBatch) {
    // Scale the test by the number of writer threads, so it does not start failing if maxThreads
    // changes.
    const int kNumEntries = _workerPool->getStats().options.maxThreads * 1000;

    std::vector<OplogEntry> prepareOps;
    std::vector<BSONObj> cruds1;
    std::vector<BSONObj> cruds2;
    cruds1.reserve(kNumEntries);
    cruds2.reserve(kNumEntries);

    for (int i = 0; i < kNumEntries; i++) {
        cruds1.push_back(BSON("op" << "i"
                                   << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                                   << BSON("_id" << i)));
        cruds2.push_back(BSON("op" << "i"
                                   << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                                   << BSON("_id" << i + kNumEntries)));
    }

    prepareOps.push_back(makePrepareOplogEntry(cruds1, {Timestamp(1, 1), 1}, _lsid1, _txnNum1));
    prepareOps.push_back(makePrepareOplogEntry(cruds2, {Timestamp(1, 2), 1}, _lsid2, _txnNum2));

    WriterVectors prepareWriterVectors(_workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedPrepareOps;
    _applier->fillWriterVectors_forTest(
        _opCtx.get(), &prepareOps, &prepareWriterVectors, &derivedPrepareOps);

    // Verify the config.transactions collection got one entry for each prepared transaction.
    int txnTableOps = filterConfigTransactionsEntriesFromWriterVectors(prepareWriterVectors);
    ASSERT_EQ(2, txnTableOps);

    // Verify each top-level transaction has a corresponding prepare entry in the writerVectors.
    int topLevelTxnOps = filterTopLevelTxnEntriesFromWriterVectors(prepareWriterVectors);
    ASSERT_EQ(2, topLevelTxnOps);

    // Verify each writer has been assigned operations for both prepared transactions.
    for (auto& writer : prepareWriterVectors) {
        ASSERT_EQ(2, writer.size());

        ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, writer[0].instruction);
        ASSERT_TRUE(writer[0]->shouldPrepare());
        ASSERT_NE(boost::none, writer[0].subSession);
        ASSERT_TRUE(writer[0].hasPreparedTxnOps());
        ASSERT_FALSE(writer[0].preparedTxnOps().empty());

        ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, writer[1].instruction);
        ASSERT_TRUE(writer[1]->shouldPrepare());
        ASSERT_NE(boost::none, writer[1].subSession);
        ASSERT_TRUE(writer[1].hasPreparedTxnOps());
        ASSERT_FALSE(writer[1].preparedTxnOps().empty());

        ASSERT_NE(writer[0].subSession->getSessionId(), writer[1].subSession->getSessionId());
    }

    // Test that applying a commitTransaction or abortTransaction entry in the next batch will
    // correctly split the entry and add them into those writer vectors that previously got assigned
    // the prepare entry.
    std::vector<OplogEntry> commitOps;
    commitOps.push_back(makeCommitOplogEntry(
        {Timestamp(3, 1), 1}, Timestamp(2, 1), _lsid1, _txnNum1, prepareOps[0].getOpTime()));
    commitOps.push_back(
        makeAbortOplogEntry({Timestamp(3, 2), 1}, _lsid2, _txnNum2, prepareOps[1].getOpTime()));

    WriterVectors commitWriterVectors(_workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedCommitOps;
    _applier->fillWriterVectors_forTest(
        _opCtx.get(), &commitOps, &commitWriterVectors, &derivedCommitOps);

    // Verify the config.transactions collection got one entry for each commit/abort op.
    txnTableOps = filterConfigTransactionsEntriesFromWriterVectors(commitWriterVectors);
    ASSERT_EQ(2, txnTableOps);

    // Verify each top-level transaction has a corresponding commit entry in the writerVectors.
    topLevelTxnOps = filterTopLevelTxnEntriesFromWriterVectors(commitWriterVectors);
    ASSERT_EQ(2, topLevelTxnOps);

    // Verify each writer has been assigned a split commit and abort op.
    for (size_t i = 0; i < commitWriterVectors.size(); ++i) {
        auto& commitWriter = commitWriterVectors[i];
        auto& prepareWriter = prepareWriterVectors[i];

        ASSERT_EQ(2, commitWriter.size());
        ASSERT_EQ(2, prepareWriter.size());

        ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, commitWriter[0].instruction);
        ASSERT_TRUE(commitWriter[0]->isPreparedCommit());
        ASSERT_EQ(prepareWriter[0].subSession->getSessionId(),
                  commitWriter[0].subSession->getSessionId());
        ASSERT_FALSE(commitWriter[0].hasPreparedTxnOps());

        ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, commitWriter[1].instruction);
        ASSERT_EQ(prepareWriter[1].subSession->getSessionId(),
                  commitWriter[1].subSession->getSessionId());
        ASSERT_NE(boost::none, commitWriter[1].subSession);
        ASSERT_FALSE(commitWriter[1].hasPreparedTxnOps());

        ASSERT_NE(commitWriter[0].subSession->getSessionId(),
                  commitWriter[1].subSession->getSessionId());
    }
}

TEST_F(PreparedTxnSplitTest, SingleEmptyPrepareTransaction) {
    std::vector<OplogEntry> prepareOps;
    prepareOps.push_back(makePrepareOplogEntry({}, {Timestamp(1, 1), 1}, _lsid1, _txnNum1));

    WriterVectors prepareWriterVectors(_workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedPrepareOps;
    _applier->fillWriterVectors_forTest(
        _opCtx.get(), &prepareOps, &prepareWriterVectors, &derivedPrepareOps);

    // Verify the config.transactions collection got an entry for the empty prepared transaction.
    int txnTableOps = filterConfigTransactionsEntriesFromWriterVectors(prepareWriterVectors);
    ASSERT_EQ(1, txnTableOps);

    // Verify each top-level transaction has a corresponding prepare entry in the writerVectors.
    int topLevelTxnOps = filterTopLevelTxnEntriesFromWriterVectors(prepareWriterVectors);
    ASSERT_EQ(1, topLevelTxnOps);

    // Verify exactly one writer has been assigned operation for the empty prepared transaction.
    boost::optional<uint32_t> writerId;
    for (size_t i = 0; i < prepareWriterVectors.size(); ++i) {
        auto& writer = prepareWriterVectors[i];
        ASSERT_LTE(writer.size(), 1);
        if (writer.size() == 1) {
            ASSERT_EQ(boost::none, writerId);
            writerId = i;
            ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, writer[0].instruction);
            ASSERT_TRUE(writer[0]->shouldPrepare());
            ASSERT_NE(boost::none, writer[0].subSession);
            ASSERT_TRUE(writer[0].hasPreparedTxnOps());
            ASSERT_TRUE(writer[0].preparedTxnOps().empty());
        }
    }

    // Test that applying a commitTransaction in the next batch will correctly split the entry
    // and add it into those writer vectors that previously got assigned the prepare entry.
    std::vector<OplogEntry> commitOps;
    commitOps.push_back(makeCommitOplogEntry(
        {Timestamp(3, 1), 1}, Timestamp(2, 1), _lsid1, _txnNum1, prepareOps[0].getOpTime()));

    WriterVectors commitWriterVectors(_workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedCommitOps;
    _applier->fillWriterVectors_forTest(
        _opCtx.get(), &commitOps, &commitWriterVectors, &derivedCommitOps);

    // Verify the config.transactions collection got an entry for the commit op.
    txnTableOps = filterConfigTransactionsEntriesFromWriterVectors(commitWriterVectors);
    ASSERT_EQ(1, txnTableOps);

    // Verify each top-level transaction has a corresponding commit entry in the writerVectors.
    topLevelTxnOps = filterTopLevelTxnEntriesFromWriterVectors(commitWriterVectors);
    ASSERT_EQ(1, topLevelTxnOps);

    // Verify exactly one writer has been assigned a split commit op.
    for (size_t i = 0; i < commitWriterVectors.size(); ++i) {
        auto& commitWriter = commitWriterVectors[i];
        auto& prepareWriter = prepareWriterVectors[i];
        ASSERT_LTE(commitWriter.size(), 1);
        ASSERT_LTE(prepareWriter.size(), 1);
        ASSERT_EQ(prepareWriter.size(), commitWriter.size());

        if (commitWriter.size() == 1) {
            ASSERT_EQ(writerId.get(), i);
            ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, commitWriter[0].instruction);
            ASSERT_TRUE(commitWriter[0]->isPreparedCommit());
            ASSERT_EQ(prepareWriter[0].subSession->getSessionId(),
                      commitWriter[0].subSession->getSessionId());
            ASSERT_FALSE(commitWriter[0].hasPreparedTxnOps());
        }
    }
}

// For the SinglePreparedTxnMultipleOpsOnOneDoc, we need to make sure we don't fail spuriously
// due to a hash collision.
int findDocIdWithSeparateWriterId(
    OperationContext* opCtx, const NamespaceString& nss, UUID uuid, int docId, int nWriters) {

    invariant(nWriters > 1);
    const int itersToCheck = std::min(nWriters, 10);
    CachedCollectionProperties collPropertiesCache;
    auto oplogEntry1 =
        makeOplogEntry(OpTypeEnum::kInsert, nss, uuid, BSON("_id" << docId), boost::none);
    uint32_t id1 =
        OplogApplierUtils::getOplogEntryHash(opCtx, &oplogEntry1, &collPropertiesCache) % nWriters;
    for (int newDocId = 1 + docId; newDocId <= docId + itersToCheck; newDocId++) {
        auto oplogEntry2 =
            makeOplogEntry(OpTypeEnum::kInsert, nss, uuid, BSON("_id" << newDocId), boost::none);
        uint32_t id2 =
            OplogApplierUtils::getOplogEntryHash(opCtx, &oplogEntry2, &collPropertiesCache) %
            nWriters;
        if (id1 != id2)
            return newDocId;
    }
    invariant(false,
              str::stream() << "Unable to find a non-colliding doc ID between " << docId + 1
                            << " and " << docId + itersToCheck << " inclusive");
    MONGO_UNREACHABLE;
}

TEST_F(PreparedTxnSplitTest, SinglePreparedTxnMultipleOpsOnOneDoc) {
    std::vector<OplogEntry> prepareOps;
    const int kNumDocuments = 2;
    const int kNumOpsPerDoc = 3;
    const int kNumApplierThreads = 100;
    const int kDocID1 = 1001;
    const int kDocID2 =
        findDocIdWithSeparateWriterId(_opCtx.get(), _nss, *_uuid, kDocID1, kNumApplierThreads);

    // Construct one insert, one update and one delete op for each document.
    std::vector<BSONObj> cruds;
    cruds.push_back(BSON("op" << "i"
                              << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                              << BSON("_id" << kDocID1)));
    cruds.push_back(BSON("op" << "i"
                              << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                              << BSON("_id" << kDocID2)));
    cruds.push_back(BSON("op" << "u"
                              << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                              << BSON("a" << 11) << "o2" << BSON("_id" << kDocID1)));
    cruds.push_back(BSON("op" << "u"
                              << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                              << BSON("a" << 12) << "o2" << BSON("_id" << kDocID2)));
    cruds.push_back(BSON("op" << "d"
                              << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                              << BSON("_id" << kDocID1)));
    cruds.push_back(BSON("op" << "d"
                              << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                              << BSON("_id" << kDocID2)));

    prepareOps.push_back(makePrepareOplogEntry(cruds, {Timestamp(1, 1), 1}, _lsid1, _txnNum1));

    WriterVectors prepareWriterVectors(kNumApplierThreads);
    std::vector<std::vector<OplogEntry>> derivedPrepareOps;
    _applier->fillWriterVectors_forTest(
        _opCtx.get(), &prepareOps, &prepareWriterVectors, &derivedPrepareOps);

    // Verify the config.transactions collection got an entry for the prepared transaction.
    int txnTableOps = filterConfigTransactionsEntriesFromWriterVectors(prepareWriterVectors);
    ASSERT_EQ(1, txnTableOps);

    // Verify each top-level transaction has a corresponding prepare entry in the writerVectors.
    int topLevelTxnOps = filterTopLevelTxnEntriesFromWriterVectors(prepareWriterVectors);
    ASSERT_EQ(1, topLevelTxnOps);

    // Test that applying a commitTransaction in the next batch will correctly split the entry
    // and add it into those writer vectors that previously got assigned the prepare entry.
    std::vector<OplogEntry> commitOps;
    commitOps.push_back(makeCommitOplogEntry(
        {Timestamp(3, 1), 1}, Timestamp(2, 1), _lsid1, _txnNum1, prepareOps[0].getOpTime()));

    WriterVectors commitWriterVectors(kNumApplierThreads);
    std::vector<std::vector<OplogEntry>> derivedCommitOps;
    _applier->fillWriterVectors_forTest(
        _opCtx.get(), &commitOps, &commitWriterVectors, &derivedCommitOps);

    // Verify the config.transactions collection got an entry for the commit op.
    txnTableOps = filterConfigTransactionsEntriesFromWriterVectors(commitWriterVectors);
    ASSERT_EQ(1, txnTableOps);

    // Verify each top-level transaction has a corresponding commit entry in the writerVectors.
    topLevelTxnOps = filterTopLevelTxnEntriesFromWriterVectors(commitWriterVectors);
    ASSERT_EQ(1, topLevelTxnOps);

    // Verify that ops on the same document are grouped into the same split transaction.
    int splitTxnCount = 0;
    std::set<int> docIDs;
    std::set<int> expectDocIDs{kDocID1, kDocID2};

    for (size_t i = 0; i < kNumApplierThreads; ++i) {
        auto& prepareWriter = prepareWriterVectors[i];
        auto& commitWriter = commitWriterVectors[i];

        if (prepareWriter.size()) {
            ++splitTxnCount;
            ASSERT_EQ(1, prepareWriter.size());
            ASSERT_EQ(1, commitWriter.size());

            ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp,
                      prepareWriter[0].instruction);
            ASSERT_TRUE(prepareWriter[0]->shouldPrepare());
            ASSERT_NE(boost::none, prepareWriter[0].subSession);
            ASSERT_TRUE(prepareWriter[0].hasPreparedTxnOps());
            ASSERT_EQ(kNumOpsPerDoc, prepareWriter[0].preparedTxnOps().size());

            // Check all ops in one split transaction are on the same document.
            const auto& ops = prepareWriter[0].preparedTxnOps();
            const int firstDocID = getDocumentIdFromOp(ops[0]);
            ASSERT_TRUE(std::all_of(ops.begin(), ops.end(), [=, this](const auto op) {
                return getDocumentIdFromOp(op) == firstDocID;
            }));
            docIDs.insert(firstDocID);

            ASSERT_EQ(ApplicationInstruction::applySplitPreparedTxnOp, commitWriter[0].instruction);
            ASSERT_TRUE(commitWriter[0]->isPreparedCommit());
            ASSERT_EQ(prepareWriter[0].subSession->getSessionId(),
                      commitWriter[0].subSession->getSessionId());
            ASSERT_FALSE(commitWriter[0].hasPreparedTxnOps());
        }
    }
    ASSERT_EQ(kNumDocuments, splitTxnCount);
    ASSERT_EQ(expectDocIDs, docIDs);
}

class PreparedTxnSplitSizeMetadataTest : public PreparedTxnSplitTest {
protected:
    void tearDown() override {
        SessionCatalog::get(getServiceContext())->reset_forTest();
        PreparedTxnSplitTest::tearDown();
    }

private:
    unittest::ServerParameterGuard _fastCountFlag{"featureFlagReplicatedFastCount", true};
};

TEST_F(PreparedTxnSplitSizeMetadataTest, SizeMetadataIsSummedAcrossSplits) {
    // Use a fixed large writer count so findDocIdWithSeparateWriterId reliably finds two
    // doc IDs that hash to different buckets regardless of the actual thread pool size.
    const int nWriters = 100;
    const int kDocID1 = 1001;
    const int kDocID2 =
        findDocIdWithSeparateWriterId(_opCtx.get(), _nss, *_uuid, kDocID1, nWriters);

    const int32_t kSz1 = 16;
    const int32_t kSz2 = 24;
    const CollectionHash kHash1{0x1111222233334444ULL};
    const CollectionHash kHash2{0x0102030405060708ULL};

    SingleOpSizeMetadata meta1;
    meta1.setSz(kSz1);
    meta1.setH(kHash1);
    SingleOpSizeMetadata meta2;
    meta2.setSz(kSz2);
    meta2.setH(kHash2);

    // Two inserts into the same collection, on docs that hash to different writer threads.
    std::vector<BSONObj> innerOps = {
        BSON("op" << "i" << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                  << BSON("_id" << kDocID1) << "m" << meta1.toBSON()),
        BSON("op" << "i" << "ns" << _nss.ns_forTest() << "ui" << *_uuid << "o"
                  << BSON("_id" << kDocID2) << "m" << meta2.toBSON()),
    };

    std::vector<OplogEntry> ops;
    ops.push_back(makePrepareOplogEntry(innerOps, {Timestamp(1, 1), 1}, _lsid1, _txnNum1));

    WriterVectors writerVectors(nWriters);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    int writersWithSplitPrepare = 0;
    const ApplierOperation* topLevelPrepareOp = nullptr;
    const OplogEntry* txnTableEntry = nullptr;
    for (const auto& writer : writerVectors) {
        bool writerHasSplitPrepare = false;
        for (const auto& op : writer) {
            if (op.instruction == ApplicationInstruction::applySplitPreparedTxnOp &&
                op->shouldPrepare()) {
                writerHasSplitPrepare = true;
                EXPECT_FALSE(op.preparedSizeMetadata());
            } else if (op.instruction == ApplicationInstruction::applyTopLevelPreparedTxnOp &&
                       op->shouldPrepare()) {
                ASSERT_EQ(topLevelPrepareOp, nullptr)
                    << "expected exactly one applyTopLevelPreparedTxnOp";
                topLevelPrepareOp = &op;
            } else if (op->getNss() == NamespaceString::kSessionTransactionsTableNamespace) {
                ASSERT_EQ(txnTableEntry, nullptr) << "expected exactly one config.transactions op";
                txnTableEntry = &(*op);
            }
        }
        if (writerHasSplitPrepare) {
            ++writersWithSplitPrepare;
        }
    }
    // Confirm the two ops landed in different writers — this validates the test setup.
    ASSERT_GT(writersWithSplitPrepare, 1);
    ASSERT_NE(topLevelPrepareOp, nullptr);
    ASSERT_NE(txnTableEntry, nullptr);

    // Verify preparedSizeMetadata on the top-level prepare ApplierOperation.
    const auto& preparedSizeMetadata = topLevelPrepareOp->preparedSizeMetadata();
    ASSERT_TRUE(preparedSizeMetadata);
    ASSERT_EQ(1, preparedSizeMetadata->size());
    const auto& topLevelEntry = (*preparedSizeMetadata)[0];
    EXPECT_EQ(topLevelEntry.getUuid(), *_uuid);
    EXPECT_EQ(topLevelEntry.getSz(), kSz1 + kSz2);
    EXPECT_EQ(topLevelEntry.getCt(), 2);
    EXPECT_EQ(topLevelEntry.getH(), kHash1 ^ kHash2);

    // The "o" field of a single-entry prepare update is the full SessionTxnRecord BSON.
    auto txnRecord = SessionTxnRecord::parse(txnTableEntry->getObject(),
                                             IDLParserContext{"SizeMetadataIsSummedAcrossSplits"});
    const auto& sizeMetadata = txnRecord.getSizeMetadata();
    ASSERT_TRUE(sizeMetadata.has_value());

    // Both inserts are on the same collection; the "m" array has one entry with summed totals.
    ASSERT_EQ(1, sizeMetadata->size());
    const auto& entry = (*sizeMetadata)[0];
    EXPECT_EQ(entry.getUuid(), *_uuid);
    EXPECT_EQ(entry.getSz(), kSz1 + kSz2);
    EXPECT_EQ(entry.getCt(), 2);  // two inserts
    EXPECT_EQ(entry.getH(), kHash1 ^ kHash2);
}

TEST_F(PreparedTxnSplitSizeMetadataTest, SecondaryPrepareAppliesSizeMetadataToTopLevelParticipant) {
    createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
    const auto nss1 = NamespaceString::createNamespaceString_forTest("test.prepSizeMeta1");
    const auto nss2 = NamespaceString::createNamespaceString_forTest("test.prepSizeMeta2");
    const auto uuid1 = createCollectionWithUuid(_opCtx.get(), nss1);
    const auto uuid2 = createCollectionWithUuid(_opCtx.get(), nss2);

    const int kDocID1 = 1001;
    const int kDocID2 = 1002;

    const int32_t kSz1 = 16;
    const int32_t kSz2 = 24;
    const int32_t kSz3 = 32;
    const CollectionHash kHash1{0x1111222233334444ULL};
    const CollectionHash kHash2{0x0102030405060708ULL};

    SingleOpSizeMetadata meta1;
    meta1.setSz(kSz1);
    meta1.setH(kHash1);
    SingleOpSizeMetadata meta2;
    meta2.setSz(kSz2);
    meta2.setH(kHash2);
    SingleOpSizeMetadata meta3;
    meta3.setSz(kSz3);

    std::vector<BSONObj> innerOps = {
        BSON("op" << "i" << "ns" << nss1.ns_forTest() << "ui" << uuid1 << "o"
                  << BSON("_id" << kDocID1) << "m" << meta1.toBSON()),
        BSON("op" << "i" << "ns" << nss1.ns_forTest() << "ui" << uuid1 << "o"
                  << BSON("_id" << kDocID2) << "m" << meta2.toBSON()),
        BSON("op" << "i" << "ns" << nss2.ns_forTest() << "ui" << uuid2 << "o" << BSON("_id" << 1)
                  << "m" << meta3.toBSON()),
    };

    const auto prepareOp = makePrepareOplogEntry(innerOps, {Timestamp(1, 1), 1}, _lsid1, _txnNum1);

    NoopOplogApplierObserver observer;
    OplogApplierImpl oplogApplier(
        /*executor=*/nullptr,
        /*oplogBuffer=*/nullptr,
        &observer,
        ReplicationCoordinator::get(_opCtx.get()),
        getConsistencyMarkers(),
        getStorageInterface(),
        repl::OplogApplier::Options(repl::OplogApplication::Mode::kSecondary, false),
        _workerPool.get());

    getStorageInterface()->oplogDiskLocRegister(_opCtx.get(), prepareOp.getTimestamp(), true);
    ASSERT_OK(oplogApplier.applyOplogBatch(_opCtx.get(), {prepareOp}));

    {
        auto newClient =
            getServiceContext()->getService()->makeClient("verifyPreparedSizeMetadata");
        AlternativeClientRegion acr(newClient);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(_lsid1);
        opCtx->setTxnNumber(_txnNum1);
        opCtx->setInMultiDocumentTransaction();

        auto ocs = MongoDSessionCatalog::get(opCtx)->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);
        txnParticipant.beginOrContinue(opCtx,
                                       {_txnNum1},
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

// Tests that container ops packing multiple keys are split apart before being distributed, so that
// every op touching a given key is assigned to the same writer thread. Without the split, an insert
// of a batch of keys and a delete of one of those keys can land on different threads and race.
class ContainerOpWriterVectorTest : public OplogApplierImplTest {
protected:
    void setUp() override {
        OplogApplierImplTest::setUp();
        _workerPool = makeReplWorkerPool();
        _applier = std::make_unique<OplogApplierImpl>(
            nullptr,  // executor
            nullptr,  // oplogBuffer
            &_observer,
            ReplicationCoordinator::get(_opCtx.get()),
            getConsistencyMarkers(),
            getStorageInterface(),
            OplogApplier::Options(OplogApplication::Mode::kSecondary, false),
            _workerPool.get());
    }

    OplogEntry makeContainerOp(OpTime opTime, OpTypeEnum opType, const BSONObj& o) {
        return OplogEntry(DurableOplogEntry(DurableOplogEntryParams{
            .opTime = opTime,
            .opType = opType,
            .nss = NamespaceString::kContainerNamespace,
            .container = kIdent,
            .oField = o,
            .wallClockTime = Date_t::now(),
        }));
    }

    static BSONBinData bytesKey(std::string_view key) {
        return BSONBinData(key.data(), key.size(), BinDataGeneral);
    }

    // Builds a container op suitable for nesting in an applyOps entry.
    static ReplOperation makeContainerReplOp(OpTypeEnum type, const BSONObj& o) {
        ReplOperation op;
        op.setOpType(type);
        op.setNss(NamespaceString::kContainerNamespace);
        op.setContainer(kIdent);
        op.setObject(o);
        return op;
    }

    size_t countOpsOnNss(const std::vector<std::vector<ApplierOperation>>& writerVectors,
                         const NamespaceString& nss) {
        size_t count = 0;
        for (const auto& writer : writerVectors) {
            count += std::count_if(writer.begin(), writer.end(), [&](const ApplierOperation& op) {
                return op->getNss() == nss;
            });
        }
        return count;
    }

    // Returns the index of the writer vector holding the single container op whose 'o' field equals
    // 'expectedO', asserting that exactly one op across all writers matches.
    size_t writerFor(const std::vector<std::vector<ApplierOperation>>& writerVectors,
                     const BSONObj& expectedO) {
        boost::optional<size_t> found;
        for (size_t i = 0; i < writerVectors.size(); ++i) {
            for (const auto& op : writerVectors[i]) {
                if (op->isContainerOpType() &&
                    SimpleBSONObjComparator::kInstance.evaluate(op->getObject() == expectedO)) {
                    ASSERT_FALSE(found.has_value())
                        << "more than one writer got " << expectedO.toString();
                    found = i;
                }
            }
        }
        ASSERT_TRUE(found.has_value()) << "no writer got " << expectedO.toString();
        return *found;
    }

    size_t countContainerOps(const std::vector<std::vector<ApplierOperation>>& writerVectors) {
        size_t count = 0;
        for (const auto& writer : writerVectors) {
            count += std::count_if(writer.begin(), writer.end(), [](const ApplierOperation& op) {
                return op->isContainerOpType();
            });
        }
        return count;
    }

    uint32_t hashOf(OplogEntry& op) {
        CachedCollectionProperties collPropertiesCache;
        return OplogApplierUtils::getOplogEntryHash(_opCtx.get(), &op, &collPropertiesCache);
    }

    // Asserts that 'packed' expands to entries hashing exactly like scalar entries built from
    // 'expectedScalarOs', in order.
    //
    // This compares raw hashes rather than writer indices on purpose. A writer index is
    // 'hash % numWriters', so two different hashes collide onto one writer once every numWriters
    // times; an expansion that produced the right op count with a wrong key could pass a
    // writer-index check by luck. Hash equality admits no such collision.
    void assertExpansionHashesMatchScalars(const OplogEntry& packed,
                                           OpTypeEnum type,
                                           const std::vector<BSONObj>& expectedScalarOs) {
        auto expanded = OplogApplierUtils::expandBatchedContainerOp(packed);
        ASSERT_TRUE(expanded.has_value());
        ASSERT_EQ(expectedScalarOs.size(), expanded->size());

        for (size_t i = 0; i < expanded->size(); ++i) {
            auto scalar = makeContainerOp({Timestamp(9, 9), 1}, type, expectedScalarOs[i]);
            ASSERT_EQ(hashOf((*expanded)[i]), hashOf(scalar))
                << "expanded[" << i << "] o=" << (*expanded)[i].getObject().toString()
                << " did not hash like scalar o=" << expectedScalarOs[i].toString();
        }
    }

    static constexpr std::string_view kIdent = "test-ident";
    NoopOplogApplierObserver _observer;
    std::unique_ptr<ThreadPool> _workerPool;
    std::unique_ptr<OplogApplierImpl> _applier;
};

TEST_F(ContainerOpWriterVectorTest, BytesKeyArrayInsertIsSplitPerKey) {
    auto value = BSONBinData("V", 1, BinDataGeneral);
    std::vector<OplogEntry> ops{
        makeContainerOp({Timestamp(1, 1), 1},
                        OpTypeEnum::kContainerInsert,
                        BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2") << bytesKey("K3"))
                                 << "v" << value)),
        // A single-key delete of one of the batched keys, as generated when batching is off or when
        // only one key is deleted.
        makeContainerOp(
            {Timestamp(1, 2), 1}, OpTypeEnum::kContainerDelete, BSON("k" << bytesKey("K2"))),
    };

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    // Three single-key inserts plus the delete.
    ASSERT_EQ(4, countContainerOps(writerVectors));

    // The insert of K2 and the delete of K2 must be applied by the same thread.
    ASSERT_EQ(writerFor(writerVectors, BSON("k" << bytesKey("K2") << "v" << value)),
              writerFor(writerVectors, BSON("k" << bytesKey("K2"))));
}

TEST_F(ContainerOpWriterVectorTest, IntKeyRangeInsertIsSplitPerKey) {
    const int64_t base = 100;
    auto v0 = BSONBinData("A", 1, BinDataGeneral);
    auto v1 = BSONBinData("B", 1, BinDataGeneral);

    std::vector<OplogEntry> ops{
        // An int base key with an array of values covers the keys 'base' and 'base + 1'.
        makeContainerOp({Timestamp(1, 1), 1},
                        OpTypeEnum::kContainerInsert,
                        BSON("k" << base << "v" << BSON_ARRAY(v0 << v1))),
        // A delete of the second key in that range, which only hashes to the same thread if the
        // range was expanded; the packed entry only ever names 'base'.
        makeContainerOp(
            {Timestamp(1, 2), 1}, OpTypeEnum::kContainerDelete, BSON("k" << (base + 1))),
    };

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    ASSERT_EQ(3, countContainerOps(writerVectors));
    ASSERT_EQ(writerFor(writerVectors, BSON("k" << (base + 1) << "v" << v1)),
              writerFor(writerVectors, BSON("k" << (base + 1))));
}

TEST_F(ContainerOpWriterVectorTest, KeyArrayDeleteIsSplitPerKey) {
    auto value = BSONBinData("V", 1, BinDataGeneral);
    std::vector<OplogEntry> ops{
        makeContainerOp({Timestamp(1, 1), 1},
                        OpTypeEnum::kContainerInsert,
                        BSON("k" << bytesKey("K2") << "v" << value)),
        makeContainerOp({Timestamp(1, 2), 1},
                        OpTypeEnum::kContainerDelete,
                        BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2")))),
    };

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    ASSERT_EQ(3, countContainerOps(writerVectors));
    ASSERT_EQ(writerFor(writerVectors, BSON("k" << bytesKey("K2") << "v" << value)),
              writerFor(writerVectors, BSON("k" << bytesKey("K2"))));
}

TEST_F(ContainerOpWriterVectorTest, PairedKeyAndValueArraysAreSplitPairwise) {
    auto v1 = BSONBinData("A", 1, BinDataGeneral);
    auto v2 = BSONBinData("B", 1, BinDataGeneral);

    std::vector<OplogEntry> ops{
        makeContainerOp({Timestamp(1, 1), 1},
                        OpTypeEnum::kContainerInsert,
                        BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2")) << "v"
                                 << BSON_ARRAY(v1 << v2))),
        makeContainerOp(
            {Timestamp(1, 2), 1}, OpTypeEnum::kContainerDelete, BSON("k" << bytesKey("K2"))),
    };

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    ASSERT_EQ(3, countContainerOps(writerVectors));
    // Each key keeps its own paired value.
    ASSERT_EQ(writerFor(writerVectors, BSON("k" << bytesKey("K2") << "v" << v2)),
              writerFor(writerVectors, BSON("k" << bytesKey("K2"))));
}

TEST_F(ContainerOpWriterVectorTest, SingleKeyOpsAreNotExpanded) {
    auto value = BSONBinData("V", 1, BinDataGeneral);
    std::vector<OplogEntry> ops{
        makeContainerOp({Timestamp(1, 1), 1},
                        OpTypeEnum::kContainerInsert,
                        BSON("k" << bytesKey("K1") << "v" << value)),
    };

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    ASSERT_EQ(1, countContainerOps(writerVectors));
    // No expansion means no derived ops were needed to own the split entries.
    ASSERT_TRUE(derivedOps.empty());
}

// A packed entry with no keys writes nothing, so it must be dropped rather than passed through.
// Passing it through would trip the tassert in getContainerKeyHash(), since it is still a packed
// entry; this is why expandBatchedContainerOp() distinguishes an empty expansion (drop) from
// boost::none (not packed, apply as is).
TEST_F(ContainerOpWriterVectorTest, EmptyKeyArrayEntryIsDroppedRatherThanApplied) {
    auto value = BSONBinData("V", 1, BinDataGeneral);
    auto emptyInsert = makeContainerOp({Timestamp(1, 1), 1},
                                       OpTypeEnum::kContainerInsert,
                                       BSON("k" << BSONArray() << "v" << value));
    auto emptyDelete = makeContainerOp(
        {Timestamp(1, 2), 1}, OpTypeEnum::kContainerDelete, BSON("k" << BSONArray()));

    // An empty expansion is not the same as no expansion: both are packed entries, so both return
    // a value, but that value holds no ops.
    for (const auto* packed : {&emptyInsert, &emptyDelete}) {
        auto expanded = OplogApplierUtils::expandBatchedContainerOp(*packed);
        ASSERT_TRUE(expanded.has_value()) << packed->toStringForLogging();
        ASSERT_TRUE(expanded->empty()) << packed->toStringForLogging();
    }

    // The empty entries are dropped and the rest of the batch is distributed as usual.
    std::vector<OplogEntry> ops{
        emptyInsert,
        emptyDelete,
        makeContainerOp({Timestamp(1, 3), 1},
                        OpTypeEnum::kContainerInsert,
                        BSON("k" << bytesKey("K1") << "v" << value)),
    };

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    ASSERT_EQ(1, countContainerOps(writerVectors));
    // The surviving op is the single-key insert; writerFor() asserts it is present exactly once.
    writerFor(writerVectors, BSON("k" << bytesKey("K1") << "v" << value));
}

// Every entry an expansion produces must carry the optime of the packed entry it came from.
// applyContainerOperations() commits a group of container ops at the timestamp of the first one and
// uasserts (12337302) that the rest agree, and the recovery unit's commit timestamp is taken from
// that same field, so an expanded entry that lost or altered its 'ts' would either fail to apply or
// commit at the wrong point in the oplog.
TEST_F(ContainerOpWriterVectorTest, ExpandedEntriesKeepOriginalCommitTimestamp) {
    const OpTime opTime{Timestamp(7, 3), 2};
    auto v0 = BSONBinData("A", 1, BinDataGeneral);
    auto v1 = BSONBinData("B", 1, BinDataGeneral);

    // One case per expansion shape, since each rebuilds the 'o' field differently.
    const std::vector<std::pair<OpTypeEnum, BSONObj>> packedCases{
        // Array of keys sharing one value.
        {OpTypeEnum::kContainerInsert,
         BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2")) << "v" << v0)},
        // Paired arrays of keys and values.
        {OpTypeEnum::kContainerInsert,
         BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2")) << "v" << BSON_ARRAY(v0 << v1))},
        // Int base key with an array of values, where the keys are synthesized rather than copied.
        {OpTypeEnum::kContainerInsert, BSON("k" << int64_t{100} << "v" << BSON_ARRAY(v0 << v1))},
        // Array of keys to delete.
        {OpTypeEnum::kContainerDelete, BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2")))},
    };

    for (const auto& [type, o] : packedCases) {
        auto packed = makeContainerOp(opTime, type, o);
        auto expanded = OplogApplierUtils::expandBatchedContainerOp(packed);
        ASSERT_TRUE(expanded.has_value()) << o.toString();
        ASSERT_EQ(2, expanded->size()) << o.toString();

        for (const auto& op : *expanded) {
            ASSERT_EQ(opTime, op.getOpTime()) << o.toString();
            ASSERT_EQ(opTime.getTimestamp(), op.getTimestamp()) << o.toString();
            ASSERT_EQ(packed.getWallClockTime(), op.getWallClockTime()) << o.toString();
            // The container the keys belong to must survive the rebuild too, since the commit
            // grouping keys off of it.
            ASSERT_EQ(packed.getContainer(), op.getContainer()) << o.toString();
        }
    }
}

// The existing ContainerOplogEntryHashesOnKey and ContainerUpdateOplogEntryHashesOnKey tests pin
// this invariant for scalar keys. These extend it to the packed shapes, which is the gap the
// scatter bug slipped through.
TEST_F(ContainerOpWriterVectorTest, ExpandedBytesKeyArrayHashesLikeScalarEntries) {
    auto v = BSONBinData("V", 1, BinDataGeneral);
    auto packed = makeContainerOp(
        {Timestamp(1, 1), 1},
        OpTypeEnum::kContainerInsert,
        BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2") << bytesKey("K3")) << "v" << v));

    assertExpansionHashesMatchScalars(packed,
                                      OpTypeEnum::kContainerInsert,
                                      {BSON("k" << bytesKey("K1") << "v" << v),
                                       BSON("k" << bytesKey("K2") << "v" << v),
                                       BSON("k" << bytesKey("K3") << "v" << v)});
}

TEST_F(ContainerOpWriterVectorTest, ExpandedIntKeyRangeHashesLikeScalarEntries) {
    const int64_t base = 100;
    auto v0 = BSONBinData("A", 1, BinDataGeneral);
    auto v1 = BSONBinData("B", 1, BinDataGeneral);

    auto packed = makeContainerOp({Timestamp(1, 1), 1},
                                  OpTypeEnum::kContainerInsert,
                                  BSON("k" << base << "v" << BSON_ARRAY(v0 << v1)));

    // Note the second key is 'base + 1', which the packed entry never names.
    assertExpansionHashesMatchScalars(
        packed,
        OpTypeEnum::kContainerInsert,
        {BSON("k" << base << "v" << v0), BSON("k" << (base + 1) << "v" << v1)});
}

TEST_F(ContainerOpWriterVectorTest, ExpandedPairedArraysHashLikeScalarEntries) {
    auto v1 = BSONBinData("A", 1, BinDataGeneral);
    auto v2 = BSONBinData("B", 1, BinDataGeneral);

    auto packed = makeContainerOp(
        {Timestamp(1, 1), 1},
        OpTypeEnum::kContainerInsert,
        BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2")) << "v" << BSON_ARRAY(v1 << v2)));

    assertExpansionHashesMatchScalars(
        packed,
        OpTypeEnum::kContainerInsert,
        {BSON("k" << bytesKey("K1") << "v" << v1), BSON("k" << bytesKey("K2") << "v" << v2)});
}

TEST_F(ContainerOpWriterVectorTest, ExpandedKeyArrayDeleteHashesLikeScalarEntries) {
    auto packed = makeContainerOp({Timestamp(1, 1), 1},
                                  OpTypeEnum::kContainerDelete,
                                  BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2"))));

    assertExpansionHashesMatchScalars(packed,
                                      OpTypeEnum::kContainerDelete,
                                      {BSON("k" << bytesKey("K1")), BSON("k" << bytesKey("K2"))});
}

// Guards against the hash degenerating to something key-independent, which would make every
// assertion above pass vacuously.
TEST_F(ContainerOpWriterVectorTest, DistinctKeysInOneExpansionHashDifferently) {
    auto packed = makeContainerOp(
        {Timestamp(1, 1), 1},
        OpTypeEnum::kContainerInsert,
        BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2") << bytesKey("K3"))));

    auto expanded = OplogApplierUtils::expandBatchedContainerOp(packed);
    ASSERT_TRUE(expanded.has_value());
    ASSERT_EQ(3, expanded->size());

    ASSERT_NOT_EQUALS(hashOf((*expanded)[0]), hashOf((*expanded)[1]));
    ASSERT_NOT_EQUALS(hashOf((*expanded)[1]), hashOf((*expanded)[2]));
    ASSERT_NOT_EQUALS(hashOf((*expanded)[0]), hashOf((*expanded)[2]));
}

// The tests above build standalone container entries, which take the single-op expansion path.
// Container writes generated under a BatchedWriteContext instead arrive nested in a
// non-transactional applyOps, which is the path primary-driven index build writes actually take,
// and which goes through the bulk expandBatchedContainerOps() instead.
TEST_F(ContainerOpWriterVectorTest, PackedContainerOpsNestedInApplyOpsAreExpanded) {
    auto v = BSONBinData("V", 1, BinDataGeneral);
    const auto crudNss = NamespaceString::createNamespaceString_forTest("test.coll");

    // A non-container op in the same applyOps, to cover the branch of the bulk loop that carries
    // ops over untouched.
    ReplOperation crudOp;
    crudOp.setOpType(OpTypeEnum::kInsert);
    crudOp.setNss(crudNss);
    crudOp.setUuid(UUID::gen());
    crudOp.setObject(BSON("_id" << 1));

    std::vector<ReplOperation> innerOps{
        makeContainerReplOp(OpTypeEnum::kContainerInsert,
                            BSON("k"
                                 << BSON_ARRAY(bytesKey("K1") << bytesKey("K2") << bytesKey("K3"))
                                 << "v" << v)),
        crudOp,
        makeContainerReplOp(OpTypeEnum::kContainerDelete, BSON("k" << bytesKey("K2"))),
    };

    std::vector<OplogEntry> ops{
        addMultiOpType(makeApplyOpsOplogEntry({Timestamp(1, 1), 1},
                                              innerOps,
                                              {},
                                              Date_t::now(),
                                              {},
                                              /*prevWriteOpTimeInTransaction=*/boost::none),
                       MultiOplogEntryType::kApplyOpsAppliedSeparately)};

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    // The packed insert became three single-key inserts, plus the delete.
    ASSERT_EQ(4, countContainerOps(writerVectors));

    // The insert of K2 and the delete of K2 must still land on the same thread.
    ASSERT_EQ(writerFor(writerVectors, BSON("k" << bytesKey("K2") << "v" << v)),
              writerFor(writerVectors, BSON("k" << bytesKey("K2"))));

    // The non-container op survives the rebuild rather than being dropped.
    ASSERT_EQ(1, countOpsOnNss(writerVectors, crudNss));
}

// A packed op holding a single key still has to be expanded, even though doing so leaves the op
// count unchanged. This guards expandBatchedContainerOps() against deciding whether an expansion is
// needed from the expanded count alone: were this entry left packed, it would reach writer thread
// assignment as a packed entry and trip its assertion.
TEST_F(ContainerOpWriterVectorTest, SingleElementKeyArrayInApplyOpsIsStillExpanded) {
    auto v = BSONBinData("V", 1, BinDataGeneral);

    std::vector<ReplOperation> innerOps{makeContainerReplOp(
        OpTypeEnum::kContainerInsert, BSON("k" << BSON_ARRAY(bytesKey("K1")) << "v" << v))};

    std::vector<OplogEntry> ops{
        addMultiOpType(makeApplyOpsOplogEntry({Timestamp(1, 1), 1},
                                              innerOps,
                                              {},
                                              Date_t::now(),
                                              {},
                                              /*prevWriteOpTimeInTransaction=*/boost::none),
                       MultiOplogEntryType::kApplyOpsAppliedSeparately)};

    std::vector<std::vector<ApplierOperation>> writerVectors(
        _workerPool->getStats().options.maxThreads);
    std::vector<std::vector<OplogEntry>> derivedOps;
    _applier->fillWriterVectors_forTest(_opCtx.get(), &ops, &writerVectors, &derivedOps);

    ASSERT_EQ(1, countContainerOps(writerVectors));

    // The surviving op holds the scalar key, not the one element array it arrived as. writerFor()
    // asserts exactly one op matches.
    std::ignore = writerFor(writerVectors, BSON("k" << bytesKey("K1") << "v" << v));
}

using ContainerOpWriterVectorDeathTest = ContainerOpWriterVectorTest;

// The backstop for any distribution path that forgets to expand: a packed entry must fail loudly at
// writer assignment rather than silently scatter its keys across threads.
DEATH_TEST_F(ContainerOpWriterVectorDeathTest,
             PackedEntryReachingWriterAssignmentFails,
             "container op packing multiple keys reached writer thread assignment") {
    auto packed = makeContainerOp({Timestamp(1, 1), 1},
                                  OpTypeEnum::kContainerInsert,
                                  BSON("k" << BSON_ARRAY(bytesKey("K1") << bytesKey("K2"))));
    std::ignore = hashOf(packed);
}

/**
 * Applies new-primary no-ops as a secondary would, against the real consistency markers, so that
 * the tests can read the groupId collection at a timestamp.
 */
class RecordIdsGroupClearOplogApplierTest : public OplogApplierImplTest {
protected:
    void setUp() override {
        OplogApplierImplTest::setUp();
        ASSERT_OK(
            ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_SECONDARY));

        // Replace the fixture's mock markers with the real ones, which read and write the groupId
        // collection.
        ReplicationProcess::set(
            serviceContext,
            std::make_unique<ReplicationProcess>(
                getStorageInterface(),
                std::make_unique<ReplicationConsistencyMarkersImpl>(getStorageInterface()),
                std::make_unique<ReplicationRecoveryMock>()));
        // Initialize them as mongod does at startup, before replication starts: create the internal
        // collections, including the groupId collection unless the persistence provider mandates
        // replicated RecordIds, and load the membership cache.
        ASSERT_OK(getConsistencyMarkers()->initInternalCollections(_opCtx.get()));
        getConsistencyMarkers()->reloadEffectiveRecordIdsGroupId(_opCtx.get());
    }

    /**
     * Makes this node a member of 'membership', as a mint at its foundingOpTime would have.
     */
    void holdGroup(const RecordIdsGroupMembership& membership) {
        ASSERT_TRUE(recordIdsGroupIdCollectionExists());
        UnreplicatedWritesBlock uwb(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(shard_role_details::getRecoveryUnit(_opCtx.get())
                      ->setTimestamp(membership.foundingOpTime.getTimestamp()));
        getConsistencyMarkers()->setRecordIdsGroupId(
            _opCtx.get(), membership.groupId, membership.foundingOpTime);
        wuow.commit();
    }

    void applyNoopObject(const OpTime& opTime, const BSONObj& o) {
        const auto op =
            makeOplogEntry(opTime, OpTypeEnum::kNoop, NamespaceString(), boost::none, o);
        ASSERT_TRUE(op.isNewPrimaryNoop());
        ASSERT_OK(_applyOplogEntryOrGroupedInsertsWrapper(
            _opCtx.get(), ApplierOperation{&op}, OplogApplication::Mode::kSecondary));
    }

    void applyNoop(const OpTime& opTime,
                   const boost::optional<RecordIdsGroupMembership>& announced) {
        applyNoopObject(opTime, makeNewPrimaryNoopObject(announced));
    }

    bool recordIdsGroupIdCollectionExists() {
        return CollectionCatalog::get(_opCtx.get())
                   ->lookupCollectionByNamespace(_opCtx.get(), kRecordIdsGroupIdNss) != nullptr;
    }

    /**
     * Returns the first record of 'nss' as of 'ts', reading the record store directly so that the
     * read honors the provided timestamp.
     */
    boost::optional<BSONObj> findFirstRecordAt(const NamespaceString& nss, Timestamp ts) {
        ReadSourceScope readSourceScope(_opCtx.get(), RecoveryUnit::ReadSource::kProvided, ts);
        auto coll = acquireCollection(_opCtx.get(),
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          _opCtx.get(), nss, AcquisitionPrerequisites::kRead),
                                      MODE_IS);
        ASSERT_TRUE(coll.exists());
        auto cursor = coll.getCollectionPtr()->getRecordStore()->getCursor(
            _opCtx.get(), *shard_role_details::getRecoveryUnit(_opCtx.get()));
        auto record = cursor->next();
        if (!record) {
            return boost::none;
        }
        return record->data.toBson().getOwned();
    }

    void assertHolds(const RecordIdsGroupMembership& membership) {
        ASSERT_EQ(getConsistencyMarkers()->getEffectiveRecordIdsGroupId(_opCtx.get()), membership);
        auto doc = getConsistencyMarkers()->getRecordIdsGroupId(_opCtx.get());
        ASSERT_TRUE(doc);
        ASSERT_EQ(doc->getGroupId(), membership.groupId);
        ASSERT_EQ(doc->getFoundingOpTime(), membership.foundingOpTime);
    }

    /**
     * Asserts that the node is groupless and that the clear was a fenced one: the groupId document
     * for 'clearedGroupId' still exists just before 'clearTs' and is deleted at 'clearTs', with the
     * collection left in place. That is what lets recover-to-stable to a point before the clear,
     * such as rolling back a flapped term, restore the membership together with the data.
     */
    void assertClearedAt(Timestamp clearTs, const UUID& clearedGroupId) {
        ASSERT_FALSE(getConsistencyMarkers()->getEffectiveRecordIdsGroupId(_opCtx.get()));
        ASSERT_FALSE(getConsistencyMarkers()->getRecordIdsGroupId(_opCtx.get()));
        ASSERT_TRUE(recordIdsGroupIdCollectionExists());

        ASSERT_FALSE(findFirstRecordAt(kRecordIdsGroupIdNss, clearTs));
        auto docBeforeClear =
            findFirstRecordAt(kRecordIdsGroupIdNss, Timestamp(clearTs.asULL() - 1));
        ASSERT_TRUE(docBeforeClear);
        ASSERT_EQ(UUID::parse((*docBeforeClear)["groupId"]).getValue(), clearedGroupId);
    }

    const NamespaceString kRecordIdsGroupIdNss = NamespaceString::kDefaultRecordIdsGroupIdNamespace;
    unittest::ServerParameterGuard _featureFlag{"featureFlagRecordIdsReplicated", true};
};

TEST_F(RecordIdsGroupClearOplogApplierTest, MismatchedGroupIdClears) {
    // This node belongs to a group founded at timestamp 100, in term 1.
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    // The new primary of term 2 announces another groupId with the same foundingOpTime.
    applyNoop(OpTime(Timestamp(200, 1), 2),
              RecordIdsGroupMembership{UUID::gen(), held.foundingOpTime});
    assertClearedAt(Timestamp(200, 1), held.groupId);
}

TEST_F(RecordIdsGroupClearOplogApplierTest, MismatchedFoundingOpTimeClears) {
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    // Membership is the (groupId, foundingOpTime) pair, so the same groupId founded at another
    // OpTime is another group.
    applyNoop(OpTime(Timestamp(200, 1), 2),
              RecordIdsGroupMembership{held.groupId, OpTime(Timestamp(150, 1), 1)});
    assertClearedAt(Timestamp(200, 1), held.groupId);
}

TEST_F(RecordIdsGroupClearOplogApplierTest, AbsentGroupClears) {
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    // A groupless primary, which includes a primary running a binary that predates the
    // announcement.
    applyNoop(OpTime(Timestamp(200, 1), 2), boost::none);
    assertClearedAt(Timestamp(200, 1), held.groupId);
}

TEST_F(RecordIdsGroupClearOplogApplierTest, MalformedGroupClears) {
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    // A malformed announcement is not a usable one, so it is treated as a groupless primary's.
    applyNoopObject(
        OpTime(Timestamp(200, 1), 2),
        BSON("msg" << "new primary" << "recordIdsGroup" << BSON("groupId" << "not a UUID")));
    assertClearedAt(Timestamp(200, 1), held.groupId);
}

TEST_F(RecordIdsGroupClearOplogApplierTest, MatchingGroupIsANoop) {
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    // A re-election within this node's group: the new primary re-announces it.
    applyNoop(OpTime(Timestamp(200, 1), 2), held);
    assertHolds(held);
    ASSERT_TRUE(findFirstRecordAt(kRecordIdsGroupIdNss, Timestamp(200, 1)));
}

TEST_F(RecordIdsGroupClearOplogApplierTest, GrouplessNodeWritesNothing) {
    // A groupless node never joins a group from the oplog, and has nothing to clear: not on a
    // primary that minted a group at its own no-op, and not on a groupless primary.
    applyNoop(OpTime(Timestamp(200, 1), 2),
              RecordIdsGroupMembership{UUID::gen(), OpTime(Timestamp(200, 1), 2)});
    applyNoop(OpTime(Timestamp(300, 1), 3), boost::none);
    ASSERT_FALSE(getConsistencyMarkers()->getEffectiveRecordIdsGroupId(_opCtx.get()));
    ASSERT_FALSE(getConsistencyMarkers()->getRecordIdsGroupId(_opCtx.get()));
}

TEST_F(RecordIdsGroupClearOplogApplierTest, ClearIsIdempotent) {
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    applyNoop(OpTime(Timestamp(200, 1), 2), boost::none);
    assertClearedAt(Timestamp(200, 1), held.groupId);

    // Re-applying the same no-op, as replication recovery replays it, leaves the node groupless.
    applyNoop(OpTime(Timestamp(200, 1), 2), boost::none);
    assertClearedAt(Timestamp(200, 1), held.groupId);
}

TEST_F(RecordIdsGroupClearOplogApplierTest, FlapBackToTheOldGroupDoesNotRejoin) {
    // A node never rejoins a group from the oplog, even if a later no-op re-announces it. This node
    // starts in the group primary A founded in term 1.
    const RecordIdsGroupMembership groupA{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(groupA);

    // Term 2: primary B mints its own group, so this node leaves A's group.
    applyNoop(OpTime(Timestamp(200, 1), 2),
              RecordIdsGroupMembership{UUID::gen(), OpTime(Timestamp(200, 1), 2)});

    // Term 3: primary A re-announces its group, and this node stays groupless.
    applyNoop(OpTime(Timestamp(300, 1), 3), groupA);
    assertClearedAt(Timestamp(200, 1), groupA.groupId);
}

TEST_F(RecordIdsGroupClearOplogApplierTest, RecoverToStableBeforeTheClearRestoresTheGroup) {
    // Rolling back a term whose no-op cleared the group, as rollback does with recover-to-stable,
    // restores the membership: the clear is timestamped at the no-op's timestamp, so it is reverted
    // together with the rest of that term.
    serviceContext->getStorageEngine()->setInitialDataTimestamp(Timestamp(1, 1));
    const RecordIdsGroupMembership held{UUID::gen(), OpTime(Timestamp(100, 1), 1)};
    holdGroup(held);

    // The stable timestamp is after the group was founded and before term 2's no-op.
    serviceContext->getStorageEngine()->setStableTimestamp(Timestamp(150, 1));
    applyNoop(OpTime(Timestamp(200, 1), 2), boost::none);
    assertClearedAt(Timestamp(200, 1), held.groupId);

    {
        Lock::GlobalLock globalLock(_opCtx.get(), MODE_X);
        auto catalogState = catalog::closeCatalog(_opCtx.get());
        auto stableTimestamp =
            serviceContext->getStorageEngine()->recoverToStableTimestamp(_opCtx.get());
        ASSERT_OK(stableTimestamp);
        ASSERT_EQ(stableTimestamp.getValue(), Timestamp(150, 1));
        catalog::openCatalogAfterRollbackToStable(
            _opCtx.get(), catalogState, stableTimestamp.getValue());
    }

    // Recover-to-stable bypasses the consistency markers, so rollback reloads the membership cache
    // afterwards.
    getConsistencyMarkers()->reloadEffectiveRecordIdsGroupId(_opCtx.get());
    assertHolds(held);
}

/**
 * Attached storage in every respect except that it mandates replicated RecordIds.
 */
class ReplicatedRecordIdsMandatedPersistenceProvider : public rss::AttachedPersistenceProvider {
public:
    bool shouldUseReplicatedRecordIds() const override {
        return true;
    }
};

class RecordIdsGroupClearReplicatedRecordIdsMandatedOplogApplierTest
    : public RecordIdsGroupClearOplogApplierTest {
protected:
    Options makeServiceContextOptions() override {
        return RecordIdsGroupClearOplogApplierTest::makeServiceContextOptions()
            .setPersistenceProvider(
                std::make_unique<ReplicatedRecordIdsMandatedPersistenceProvider>());
    }
};

/**
 * Consistency markers that fail the test on any Replicated RecordIds membership access. When the
 * persistence provider mandates replicated RecordIds, applying a new-primary no-op must not
 * consult membership at all.
 */
class NoMembershipAccessConsistencyMarkers : public ReplicationConsistencyMarkersMock {
public:
    boost::optional<RecordIdsGroupMembership> getEffectiveRecordIdsGroupId(
        OperationContext*) const override {
        FAIL("Unexpected getEffectiveRecordIdsGroupId");
        return boost::none;
    }
    void clearRecordIdsGroupId(OperationContext*, RecordIdsGroupIdClearMode) override {
        FAIL("Unexpected clearRecordIdsGroupId");
    }
};

TEST_F(RecordIdsGroupClearReplicatedRecordIdsMandatedOplogApplierTest, NeverConsultsMembership) {
    ReplicationProcess::set(serviceContext,
                            std::make_unique<ReplicationProcess>(
                                getStorageInterface(),
                                std::make_unique<NoMembershipAccessConsistencyMarkers>(),
                                std::make_unique<ReplicationRecoveryMock>()));
    applyNoop(OpTime(Timestamp(200, 1), 2), boost::none);
    applyNoop(OpTime(Timestamp(300, 1), 3),
              RecordIdsGroupMembership{UUID::gen(), OpTime(Timestamp(300, 1), 3)});
}

TEST_F(RecordIdsGroupClearReplicatedRecordIdsMandatedOplogApplierTest,
       AbsentOrMismatchedGroupLeavesRidHonoringOn) {
    // The effective membership stays the provider sentinel, so rid honoring stays on, and the
    // groupId collection is never created.
    const auto sentinel = getConsistencyMarkers()->getEffectiveRecordIdsGroupId(_opCtx.get());
    ASSERT_TRUE(sentinel);

    applyNoop(OpTime(Timestamp(200, 1), 2), boost::none);
    applyNoop(OpTime(Timestamp(300, 1), 3),
              RecordIdsGroupMembership{UUID::gen(), OpTime(Timestamp(300, 1), 3)});

    ASSERT_EQ(getConsistencyMarkers()->getEffectiveRecordIdsGroupId(_opCtx.get()), sentinel);
    ASSERT_FALSE(recordIdsGroupIdCollectionExists());
}

}  // namespace
}  // namespace repl
}  // namespace mongo
