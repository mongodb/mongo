// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/op_observer/op_observer_impl.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/bsontypes_util.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/util/builder.h"
#include "mongo/client/dbclient_cursor.h"
#include "mongo/db/change_stream_pre_images_collection_manager.h"
#include "mongo/db/client.h"
#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/commands/txn_cmds_gen.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/end_of_transaction_parameter.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/batched_write_context.h"
#include "mongo/db/op_observer/change_stream_pre_images_op_observer.h"
#include "mongo/db/op_observer/find_and_modify_images_op_observer.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/op_observer_util.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/pipeline/change_stream_preimage_gen.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/read_write_concern_defaults.h"
#include "mongo/db/read_write_concern_defaults_cache_lookup_mock.h"
#include "mongo/db/read_write_concern_defaults_gen.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/image_collection_entry_gen.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/local_oplog_info.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_interface.h"
#include "mongo/db/repl/oplog_interface_local.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/repl/repl_settings.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/repl/truncate_range_oplog_entry_gen.h"
#include "mongo/db/rss/attached_storage/attached_persistence_provider.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/rss/stub_persistence_provider.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/session/session.h"
#include "mongo/db/session/session_catalog.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_options_gen.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_catalog/database.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/transaction/session_catalog_mongod_transaction_interface_impl.h"
#include "mongo/db/transaction/session_table_manager.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/db/transaction/transaction_participant_gen.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/rpc/get_status_from_command_result.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <ostream>
#include <span>
#include <string_view>
#include <utility>

#include <boost/cstdint.hpp>
#include <boost/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

using repl::OplogEntry;
using unittest::assertGet;

boost::optional<SingleOpSizeMetadata> getSizeMetadataFromOplogEntry(const OplogEntry& entry) {
    const auto& sizeMetadata = entry.getSizeMetadata();
    if (!sizeMetadata || !std::holds_alternative<SingleOpSizeMetadata>(*sizeMetadata)) {
        return boost::none;
    }
    return std::get<SingleOpSizeMetadata>(*sizeMetadata);
}

OplogEntry getInnerEntryFromApplyOpsOplogEntry(const OplogEntry& oplogEntry) {
    std::vector<repl::OplogEntry> innerEntries;
    ASSERT(oplogEntry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps);
    repl::ApplyOps::extractOperationsTo(oplogEntry, oplogEntry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 1u);
    return innerEntries[0];
}

void beginRetryableWriteWithTxnNumber(
    OperationContext* opCtx,
    TxnNumber txnNumber,
    std::unique_ptr<MongoDSessionCatalog::Session>& contextSession) {
    opCtx->setLogicalSessionId(makeLogicalSessionIdForTest());
    opCtx->setTxnNumber(txnNumber);

    auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
    contextSession = mongoDSessionCatalog->checkOutSession(opCtx);
    auto txnParticipant = TransactionParticipant::get(opCtx);
    txnParticipant.beginOrContinue(opCtx,
                                   {*opCtx->getTxnNumber()},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);
}

void beginNonRetryableTransactionWithTxnNumber(
    OperationContext* opCtx,
    TxnNumber txnNumber,
    std::unique_ptr<MongoDSessionCatalog::Session>& contextSession) {
    opCtx->setLogicalSessionId(makeLogicalSessionIdForTest());
    opCtx->setTxnNumber(txnNumber);
    opCtx->setInMultiDocumentTransaction();

    auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
    contextSession = mongoDSessionCatalog->checkOutSession(opCtx);
    auto txnParticipant = TransactionParticipant::get(opCtx);
    txnParticipant.beginOrContinue(opCtx,
                                   {*opCtx->getTxnNumber()},
                                   /*autocommit=*/false,
                                   TransactionParticipant::TransactionActions::kStart);
}

void beginRetryableInternalTransactionWithTxnNumber(
    OperationContext* opCtx,
    TxnNumber txnNumber,
    std::unique_ptr<MongoDSessionCatalog::Session>& contextSession) {
    opCtx->setLogicalSessionId(makeLogicalSessionIdWithTxnNumberAndUUIDForTest());
    opCtx->setTxnNumber(txnNumber);
    opCtx->setInMultiDocumentTransaction();

    auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
    contextSession = mongoDSessionCatalog->checkOutSession(opCtx);
    auto txnParticipant = TransactionParticipant::get(opCtx);
    txnParticipant.beginOrContinue(opCtx,
                                   {*opCtx->getTxnNumber()},
                                   /*autocommit=*/false,
                                   TransactionParticipant::TransactionActions::kStart);
}

// Returns 'applyOpsObj' with 'allowEndOfTransaction: true' appended when the end-of-transaction
// write path is enabled (feature flag and server parameter). Tests use this to build the expected
// final applyOps object for the tested gating combinations.
BSONObj withEndOfTransactionMarker(const BSONObj& applyOpsObj) {
    if (!isEndOfTransactionWritePathEnabled()) {
        return applyOpsObj;
    }
    BSONObjBuilder builder;
    builder.appendElements(applyOpsObj);
    builder.append("allowEndOfTransaction", true);
    return builder.obj();
}

template <typename OpObserverType>
void commitUnpreparedTransaction(OperationContext* opCtx, OpObserverType& opObserver) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx);
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(),
                  txnParticipant.getNumberOfPrePostImagesToWriteForTest());

    auto applyOpsOplogSlotAndOperationAssignment =
        txnOps->getApplyOpsInfo(getMaxNumberOfTransactionOperationsInSingleOplogEntry(),
                                getMaxSizeOfTransactionOperationsInSingleOplogEntryBytes(),
                                /*prepare=*/false);

    // OpObserverImpl no longer reserves optimes when committing unprepared transactions.
    // This is now done in TransactionParticipant::Participant::commitUnpreparedTransaction()
    // prior to notifying the OpObserver. For test coverage specific to empty unprepared
    // multi-document transactions, see TxnParticipantTest::EmptyUnpreparedTransactionCommit.
    std::vector<OplogSlot> reservedSlots;
    if (!txnOps->isEmpty()) {
        reservedSlots = repl::getNextOpTimes(
            opCtx, applyOpsOplogSlotAndOperationAssignment.numberOfOplogSlotsRequired);
    }

    opObserver.onUnpreparedTransactionCommit(
        opCtx, reservedSlots, *txnOps, applyOpsOplogSlotAndOperationAssignment);
}

std::vector<repl::OpTime> reserveOpTimesInSideTransaction(OperationContext* opCtx, size_t count) {
    TransactionParticipant::SideTransactionBlock sideTxn{opCtx};

    WriteUnitOfWork wuow{opCtx};
    auto reservedSlots = LocalOplogInfo::get(opCtx)->getNextOpTimes(opCtx, count);
    wuow.release();

    shard_role_details::getRecoveryUnit(opCtx)->abortUnitOfWork();
    shard_role_details::getLocker(opCtx)->endWriteUnitOfWork();

    return reservedSlots;
}

repl::OpTime reserveOpTimeInSideTransaction(OperationContext* opCtx) {
    return reserveOpTimesInSideTransaction(opCtx, 1)[0];
}

class OpObserverTest : public ServiceContextMongoDTest {
protected:
    OpObserverImpl& opObserver() {
        return *_opObserver;
    }

    boost::optional<OpObserverImpl> _opObserver;

    void setUp() override {
        // Set up mongod.
        ServiceContextMongoDTest::setUp();

        _opObserver.emplace(std::make_unique<OperationLoggerImpl>());

        auto service = getServiceContext();
        auto opCtx = cc().makeOperationContext();
        // onStepUp() relies on the storage interface to create the config.transactions table.
        repl::StorageInterface::set(service, std::make_unique<repl::StorageInterfaceImpl>());

        // Set up ReplicationCoordinator and create oplog.
        repl::ReplicationCoordinator::set(
            service,
            std::make_unique<repl::ReplicationCoordinatorMock>(service, createReplSettings()));
        repl::createOplog(opCtx.get());

        // Ensure that we are primary.
        auto replCoord = repl::ReplicationCoordinator::get(opCtx.get());
        ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));

        MongoDSessionCatalog::set(
            opCtx->getServiceContext(),
            std::make_unique<MongoDSessionCatalog>(
                std::make_unique<MongoDSessionCatalogTransactionInterfaceImpl>()));
        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx.get());
        mongoDSessionCatalog->onStepUp(opCtx.get());

        ReadWriteConcernDefaults::create(getService(), _lookupMock.getFetchDefaultsFn());

        reset(opCtx.get(), nss, uuid);
        reset(opCtx.get(), nss1, uuid1);
        reset(opCtx.get(), nss2, uuid2);
        reset(opCtx.get(), nss3, uuid3);
        reset(opCtx.get(), rridNss, rridUuid);
        reset(opCtx.get(), kNssUnderTenantId, kNssUnderTenantIdUUID);
        reset(opCtx.get(), NamespaceString::kRsOplogNamespace);
    }

    void tearDown() override {
        serverGlobalParams.clusterRole = ClusterRole::None;
    }

    void reset(OperationContext* opCtx,
               NamespaceString nss,
               boost::optional<UUID> uuid = boost::none) const {
        writeConflictRetry(opCtx, "deleteAll", nss, [&] {
            shard_role_details::getRecoveryUnit(opCtx)->setTimestampReadSource(
                RecoveryUnit::ReadSource::kNoTimestamp);
            shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();

            WriteUnitOfWork wunit(opCtx);
            AutoGetCollection collRaii(opCtx, nss, MODE_X);
            if (collRaii) {
                CollectionWriter writer{opCtx, collRaii};
                invariant(writer.getWritableCollection(opCtx)->truncate(opCtx));
            } else {
                auto db = collRaii.ensureDbExists(opCtx);
                CollectionOptions opts;
                if (uuid) {
                    opts.uuid = uuid;
                }
                if (nss == clusteredNss) {
                    opts.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
                }
                if (nss == timeseriesNss) {
                    opts.timeseries = TimeseriesOptions("t");
                    opts.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
                }
                if (nss == implicitlyReplicatedClusteredNss || nss == tempReshardingNss) {
                    opts.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
                }
                invariant(db->createCollection(opCtx,
                                               nss,
                                               opts,
                                               /*createDefaultIndexes=*/true,
                                               /*idIndex=*/BSONObj(),
                                               /*fromMigrate=*/false,
                                               /*recordIdsReplicated=*/nss == rridNss));
            }
            wunit.commit();
        });
    }

    void resetOplogAndTransactions(OperationContext* opCtx) const {
        reset(opCtx, nss);
        reset(opCtx, NamespaceString::kSessionTransactionsTableNamespace);
        reset(opCtx, NamespaceString::kConfigImagesNamespace);
        reset(opCtx, NamespaceString::kChangeStreamPreImagesNamespace);
        reset(opCtx, NamespaceString::kRsOplogNamespace);
    }

    // Assert that the oplog has the expected number of entries, and return them
    std::vector<BSONObj> getNOplogEntries(OperationContext* opCtx, int numExpected) {
        std::vector<BSONObj> allOplogEntries;
        repl::OplogInterfaceLocal oplogInterface(opCtx);

        AllowLockAcquisitionOnTimestampedUnitOfWork allowLockAcquisition(
            shard_role_details::getLocker(opCtx));
        auto oplogIter = oplogInterface.makeIterator();
        while (true) {
            StatusWith<std::pair<BSONObj, RecordId>> swEntry = oplogIter->next();
            if (swEntry.getStatus() == ErrorCodes::CollectionIsEmpty) {
                break;
            }
            allOplogEntries.push_back(swEntry.getValue().first);
        }
        if (allOplogEntries.size() != static_cast<std::size_t>(numExpected)) {
            LOGV2(5739903,
                  "Incorrect number of oplog entries made",
                  "numExpected"_attr = numExpected,
                  "numFound"_attr = allOplogEntries.size(),
                  "entries"_attr = allOplogEntries);
        }
        ASSERT_EQUALS(allOplogEntries.size(), numExpected);

        std::vector<BSONObj> ret(numExpected);
        for (int idx = numExpected - 1; idx >= 0; idx--) {
            // The oplogIterator returns the entries in reverse order.
            ret[idx] = allOplogEntries[numExpected - idx - 1];
        }

        // Some unittests reuse the same OperationContext to read the oplog and end up acquiring the
        // RSTL lock after using the OplogInterfaceLocal. This is a hack to make sure we do not hold
        // RSTL lock for prepared transactions.
        if (opCtx->inMultiDocumentTransaction() &&
            TransactionParticipant::get(opCtx).transactionIsPrepared()) {
            shard_role_details::getLocker(opCtx)->unlockRSTLforPrepare();
        }
        return ret;
    }

    // Assert that oplog only has a single entry and return that oplog entry.
    BSONObj getSingleOplogEntry(OperationContext* opCtx) {
        return getNOplogEntries(opCtx, 1).back();
    }

    BSONObj getInnerEntryFromSingleApplyOpsOplogEntry(OperationContext* opCtx) {
        auto applyOpsOplogEntry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx, 1).back()));
        return getInnerEntryFromApplyOpsOplogEntry(applyOpsOplogEntry).getEntry().toBSON();
    }

    bool didWriteImageEntryToSideCollection(OperationContext* opCtx,
                                            const LogicalSessionId& sessionId) {
        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        const auto imageEntry = Helpers::findOneForTesting(opCtx,
                                                           coll,
                                                           BSON("_id" << sessionId.toBSON()),
                                                           /*invariantOnError=*/false);
        return !imageEntry.isEmpty();
    }

    repl::ImageEntry getImageEntryFromSideCollection(OperationContext* opCtx,
                                                     const LogicalSessionId& sessionId) {
        auto sideCollection = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto doc = Helpers::findOneForTesting(opCtx,
                                              sideCollection,
                                              BSON("_id" << sessionId.toBSON()),
                                              /*invariantOnError=*/false);
        ASSERT_FALSE(doc.isEmpty())
            << "Change stream pre-image not found: " << sessionId.toBSON()
            << " (pre-images collection: " << sideCollection.nss().toStringForErrorMsg() << ")";
        return repl::ImageEntry::parse(doc, IDLParserContext("image entry"));
    }

    SessionTxnRecord getTxnRecord(OperationContext* opCtx, const LogicalSessionId& sessionId) {
        auto configTransactions = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kSessionTransactionsTableNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto doc = Helpers::findOneForTesting(opCtx,
                                              configTransactions,
                                              BSON("_id" << sessionId.toBSON()),
                                              /*invariantOnError=*/false);
        ASSERT_FALSE(doc.isEmpty())
            << "Transaction not found for session: " << sessionId.toBSON()
            << "(transactions collection: " << configTransactions.nss().toStringForErrorMsg()
            << ")";
        return SessionTxnRecord::parse(doc, IDLParserContext("txn record"));
    }

    /**
     * The caller must pass a BSONObj container to own the preImage BSONObj part of a
     * `ChangeStreamPreImage`. The `ChangeStreamPreImage` idl declares the preImage BSONObj to not
     * be owned. Thus the BSONObject returned from the collection must outlive any accesses to
     * `ChangeStreamPreImage.getPreImage`.
     */
    ChangeStreamPreImage getChangeStreamPreImage(OperationContext* opCtx,
                                                 const ChangeStreamPreImageId& preImageId,
                                                 BSONObj* container) {
        auto preImagesCollection = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kChangeStreamPreImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        *container = Helpers::findOneForTesting(opCtx,
                                                preImagesCollection,
                                                BSON("_id" << preImageId.toBSON()),
                                                /*invariantOnError=*/false);
        ASSERT_FALSE(container->isEmpty())
            << "Change stream pre-image not found: " << preImageId.toBSON()
            << " (pre-images collection: " << preImagesCollection.nss().toStringForErrorMsg()
            << ")";
        return ChangeStreamPreImage::parse(*container, IDLParserContext("pre-image"));
    }

    std::vector<IndexBuildInfo> makeSpecs(OperationContext* opCtx,
                                          const std::vector<std::string>& keys) {
        auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
        std::vector<IndexBuildInfo> indexes;
        for (size_t i = 0; i < keys.size(); ++i) {
            const auto& keyName = keys[i];
            indexes.emplace_back(
                BSON("v" << 2 << "key" << BSON(keyName << 1) << "name" << (keyName + "_1")),
                fmt::format("index-{}", i + 1),
                *storageEngine);
        }
        return indexes;
    }

    // The following helpers return the full SingleOpSizeMetadata. Insert derives the size delta
    // from the document size, while update and delete take it as an explicit argument, mirroring
    // how the write path populates it.
    boost::optional<SingleOpSizeMetadata> insertAndGetSizeMetadata(
        OperationContext* opCtx,
        const NamespaceString& ns,
        const BSONObj& doc,
        std::vector<RecordId> recordIds) {
        AutoGetCollection autoColl(opCtx, ns, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        std::vector<InsertStatement> insert;
        insert.emplace_back(doc);
        opObserver().onInserts(opCtx,
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               recordIds,
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);
        wuow.commit();
        auto entry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
        return getSizeMetadataFromOplogEntry(entry);
    }

    // Inserts all of 'docs' in a single batch and returns the size metadata of the oplog entry
    // generated for each one, in insertion order.
    std::vector<boost::optional<SingleOpSizeMetadata>> insertManyAndGetSizeMetadata(
        OperationContext* opCtx,
        const NamespaceString& ns,
        const std::vector<BSONObj>& docs,
        std::vector<RecordId> recordIds) {
        AutoGetCollection autoColl(opCtx, ns, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        std::vector<InsertStatement> inserts;
        for (const auto& doc : docs) {
            inserts.emplace_back(doc);
        }
        opObserver().onInserts(opCtx,
                               *autoColl,
                               inserts.begin(),
                               inserts.end(),
                               recordIds,
                               /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
                               /*defaultFromMigrate=*/false);
        wuow.commit();

        std::vector<boost::optional<SingleOpSizeMetadata>> sizeMetadata;
        for (const auto& entryBSON : getNOplogEntries(opCtx, docs.size())) {
            sizeMetadata.push_back(
                getSizeMetadataFromOplogEntry(assertGet(OplogEntry::parse(entryBSON))));
        }
        return sizeMetadata;
    }

    boost::optional<SingleOpSizeMetadata> updateAndGetSizeMetadata(
        OperationContext* opCtx,
        const NamespaceString& ns,
        const BSONObj& preImageDoc,
        const BSONObj& update,
        const BSONObj& updatedDoc,
        RecordId recordId,
        boost::optional<int32_t> replicatedSizeDelta) {
        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());

        CollectionUpdateArgs updateArgs{preImageDoc};
        updateArgs.criteria = preImageDoc;
        updateArgs.updatedDoc = updatedDoc;
        updateArgs.update = update;
        updateArgs.replicatedRecordId = recordId;

        AutoGetCollection autoColl(opCtx, ns, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        OplogUpdateEntryArgs updateEntryArgs(&updateArgs, *autoColl);
        updateEntryArgs.replicatedSizeDelta = replicatedSizeDelta;
        opObserver.onUpdate(opCtx, updateEntryArgs);
        wuow.commit();
        auto entry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
        return getSizeMetadataFromOplogEntry(entry);
    }

    boost::optional<SingleOpSizeMetadata> deleteAndGetSizeMetadata(
        OperationContext* opCtx,
        const NamespaceString& ns,
        const BSONObj& deletedDoc,
        RecordId replicatedRecordId,
        boost::optional<int32_t> replicatedSizeDelta) {
        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        AutoGetCollection autoColl(opCtx, ns, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        OplogDeleteEntryArgs deleteEntryArgs;
        deleteEntryArgs.replicatedRecordId = replicatedRecordId;
        deleteEntryArgs.replicatedSizeDelta = replicatedSizeDelta;
        const auto& documentKey = getDocumentKey(*autoColl, deletedDoc);
        opObserver.onDelete(
            opCtx, *autoColl, kUninitializedStmtId, deletedDoc, documentKey, deleteEntryArgs);
        wuow.commit();
        auto entry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
        return getSizeMetadataFromOplogEntry(entry);
    }

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(TenantId(OID::gen()), "testDB", "testColl");
    const UUID uuid{UUID::gen()};
    const NamespaceString nss1 = NamespaceString::createNamespaceString_forTest(
        TenantId(OID::gen()), "testDB1", "testColl1");
    const UUID uuid1{UUID::gen()};
    const NamespaceString nss2 = NamespaceString::createNamespaceString_forTest(
        TenantId(OID::gen()), "testDB2", "testColl2");
    const UUID uuid2{UUID::gen()};
    const NamespaceString nss3 =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB3", "testColl3");
    const UUID uuid3{UUID::gen()};
    // A collection that replicates its record ids, so its writes are eligible to carry a hash.
    const NamespaceString rridNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB", "rridColl");
    const UUID rridUuid{UUID::gen()};
    const NamespaceString clusteredNss = NamespaceString::createNamespaceString_forTest(
        TenantId(OID::gen()), "testDB", "clusteredColl");
    // Viewless time-series has no separate buckets namespace: the collection itself holds the
    // bucket documents, clustered on their OID '_id'.
    const NamespaceString timeseriesNss =
        NamespaceString::createNamespaceString_forTest(TenantId(OID::gen()), "testDB", "ts");
    // Resharding's temporary collection. It is renamed onto the source namespace keeping its UUID,
    // so its writes must still be hashed or the resharded collection loses hash coverage.
    const NamespaceString tempReshardingNss = NamespaceString::createNamespaceString_forTest(
        TenantId(OID::gen()), "testDB", "system.resharding.deadbeef-dead-beef-dead-beefdeadbeef");
    // An implicitly replicated collection that is also clustered on _id. config.transactions takes
    // the same shape under featureFlagClusteredConfigTransactions.
    const NamespaceString implicitlyReplicatedClusteredNss =
        NamespaceString::createNamespaceString_forTest(
            TenantId(OID::gen()), "config", "system.preimages");

    const TenantId kTenantId = TenantId(OID::gen());
    const NamespaceString kNssUnderTenantId = NamespaceString::createNamespaceString_forTest(
        boost::none, kTenantId.toString() + "_db", "testColl");
    const UUID kNssUnderTenantIdUUID{UUID::gen()};

    const BSONObj kPreImageDoc = BSON("_id" << 0 << "data"
                                            << "x");
    const BSONObj kUpdatedDoc = BSON("_id" << 0 << "data"
                                           << "y");
    const BSONObj kUpdate = BSON("$set" << BSON("data" << "y"));

    ReadWriteConcernDefaultsLookupMock _lookupMock;

private:
    // Creates a reasonable set of ReplSettings for most tests.  We need to be able to
    // override this to create a larger oplog.
    virtual repl::ReplSettings createReplSettings() {
        repl::ReplSettings settings;
        settings.setOplogSizeBytes(5 * 1024 * 1024);
        settings.setReplSetString("mySet/node1:12345");
        return settings;
    }
};

// Test suite targeting 'onCreateCollection()' behavior.
class OpObserverOnCreateCollectionTest : public OpObserverTest {
protected:
    // Validates that local catalog identifier information is replicated in the 'o2' field of an
    // 'create' oplog entry iff the server supports replicating local catalog identifiers.
    void validateReplicatedCatalogIdentifier(OperationContext* opCtx,
                                             const OplogEntry& oplogEntry,
                                             const CreateCollCatalogIdentifier& catalogIdentifier,
                                             bool catalogReplicationEnabled) {
        ASSERT_EQ(repl::CommandTypeEnum::kCreate, oplogEntry.getCommandType());
        const auto o2 = oplogEntry.getObject2();

        // The o2 field exclusively holds replicated catalog information.
        ASSERT_EQ(catalogReplicationEnabled, o2.has_value());
        if (!o2.has_value()) {
            return;
        }

        auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
        ASSERT_EQ(catalogIdentifier.catalogId,
                  RecordId::deserializeToken(o2->getField("catalogId")));
        auto identUniqueTag = storageEngine->getCollectionIdentUniqueTag(
            catalogIdentifier.ident, oplogEntry.getNss().dbName());
        ASSERT_EQ(identUniqueTag, o2->getStringField("ident"));

        bool expectIdIndexIdent = catalogIdentifier.idIndexIdent.has_value();
        ASSERT_EQ(expectIdIndexIdent, o2->hasField("idIndexIdent"));
        if (expectIdIndexIdent) {
            auto idIndexIdentUniqueTag = storageEngine->getIndexIdentUniqueTag(
                *catalogIdentifier.idIndexIdent, oplogEntry.getNss().dbName());
            ASSERT_EQ(idIndexIdentUniqueTag, o2->getStringField("idIndexIdent"));
        }
    }

    CreateCollCatalogIdentifier newCatalogIdentifier(OperationContext* opCtx,
                                                     const DatabaseName& dbName,
                                                     bool includeIdIndexIdent) {
        CreateCollCatalogIdentifier catalogIdentifier;
        catalogIdentifier.catalogId = RecordId(100);
        auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
        catalogIdentifier.ident = storageEngine->generateNewCollectionIdent(dbName);
        if (includeIdIndexIdent) {
            catalogIdentifier.idIndexIdent = storageEngine->generateNewIndexIdent(dbName);
        }
        return catalogIdentifier;
    }

    // Tests the oplog entry generated from 'onCreateCollection'. Simulates the creation of a
    // non-clustered collection.
    void testOnCreateCollBasic(bool catalogReplicationEnabled,
                               bool viewless = false,
                               bool viewlessParam = false) {
        gFeatureFlagMarkTimeseriesEventsInOplog.setForServerParameter(viewlessParam);
        unittest::ServerParameterGuard replicateLocalCatalogInfoController(
            "featureFlagReplicateLocalCatalogIdentifiers", catalogReplicationEnabled);

        auto opCtxWrapper = cc().makeOperationContext();
        auto opCtx = opCtxWrapper.get();

        // Simulate catalog information for a normal collection with a standard '_id_' index.
        ASSERT_TRUE(nss.isReplicated());
        auto catalogIdentifier =
            newCatalogIdentifier(opCtx, nss.dbName(), /*includeIdIndexIdent=*/true);
        CollectionOptions options{.uuid = uuid};

        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        {
            // Generate the create oplog entry.
            VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx);
            AutoGetCollection autoColl(opCtx, nss, MODE_X);
            WriteUnitOfWork wuow(opCtx);
            opObserver.onCreateCollection(opCtx,
                                          nss,
                                          options,
                                          /*idIndex=*/
                                          BSON("v" << 2 << "key" << BSON("_id_" << 1) << "name"
                                                   << "_id_"),
                                          repl::getNextOpTime(opCtx),
                                          catalogIdentifier,
                                          /*fromMigrate=*/false,
                                          viewless);
            wuow.commit();
        }

        const auto oplogEntryBSON = getSingleOplogEntry(opCtx);
        const auto oplogEntry = assertGet(OplogEntry::parse(oplogEntryBSON));
        validateReplicatedCatalogIdentifier(
            opCtx, oplogEntry, catalogIdentifier, catalogReplicationEnabled);
        bool isTimeseries = oplogEntryBSON.getBoolField("isTimeseries");
        ASSERT_EQ(viewless && viewlessParam, isTimeseries);
    }

    void testOnCreateCollRecordIdsReplicated(bool recordIdsReplicated) {
        unittest::ServerParameterGuard replicateLocalCatalogInfoController(
            "featureFlagReplicateLocalCatalogIdentifiers", true);
        unittest::ServerParameterGuard recordIdsReplicatedController(
            "featureFlagRecordIdsReplicated", true);

        auto opCtxWrapper = cc().makeOperationContext();
        auto opCtx = opCtxWrapper.get();

        // Simulate catalog information for a normal collection with a standard '_id_' index.
        ASSERT_TRUE(nss.isReplicated());
        auto catalogIdentifier =
            newCatalogIdentifier(opCtx, nss.dbName(), /*includeIdIndexIdent=*/true);
        CollectionOptions options{.uuid = uuid};

        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        {
            // Generate the create oplog entry.
            VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx);
            AutoGetCollection autoColl(opCtx, nss, MODE_X);
            WriteUnitOfWork wuow(opCtx);
            opObserver.onCreateCollection(opCtx,
                                          nss,
                                          options,
                                          /*idIndex=*/
                                          BSON("v" << 2 << "key" << BSON("_id_" << 1) << "name"
                                                   << "_id_"),
                                          repl::getNextOpTime(opCtx),
                                          catalogIdentifier,
                                          /*fromMigrate=*/false,
                                          false,
                                          recordIdsReplicated);
            wuow.commit();
        }

        const auto oplogEntryBSON = getSingleOplogEntry(opCtx);
        const auto oplogEntry = assertGet(OplogEntry::parse(oplogEntryBSON));
        validateReplicatedCatalogIdentifier(
            opCtx, oplogEntry, catalogIdentifier, /*catalogReplicationEnabled=*/true);
        ASSERT_TRUE(oplogEntry.getObject().hasField("recordIdsReplicated"));
        ASSERT_EQ(recordIdsReplicated, oplogEntry.getObject().getBoolField("recordIdsReplicated"));
    }

    void testOnCreateCollClustered(bool catalogReplicationEnabled) {
        unittest::ServerParameterGuard replicateLocalCatalogInfoController(
            "featureFlagReplicateLocalCatalogIdentifiers", catalogReplicationEnabled);

        auto opCtxWrapper = cc().makeOperationContext();
        auto opCtx = opCtxWrapper.get();

        CollectionOptions clusteredCollectionOptions{
            .uuid = uuid, .clusteredIndex = clustered_util::makeDefaultClusteredIdIndex()};

        // Simulate catalog information for clustered collection - clustered collections don't have
        // an explicit '_id_' index table.
        ASSERT_TRUE(nss.isReplicated());
        auto catalogIdentifier =
            newCatalogIdentifier(opCtx, nss.dbName(), /*includeIdIndexIdent=*/false);
        ASSERT_FALSE(catalogIdentifier.idIndexIdent.has_value());

        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        {
            // Generate the create oplog entry.
            VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx);
            AutoGetCollection autoColl(opCtx, nss, MODE_X);
            WriteUnitOfWork wuow(opCtx);
            opObserver.onCreateCollection(opCtx,
                                          nss,
                                          clusteredCollectionOptions,
                                          /*idIndex=*/BSONObj(),
                                          repl::getNextOpTime(opCtx),
                                          catalogIdentifier,
                                          /*fromMigrate=*/false);
            wuow.commit();
        }

        const auto oplogEntryBSON = getSingleOplogEntry(opCtx);
        const auto oplogEntry = assertGet(OplogEntry::parse(oplogEntryBSON));
        validateReplicatedCatalogIdentifier(
            opCtx, oplogEntry, catalogIdentifier, catalogReplicationEnabled);
    }

    // Tests that the presences or absence of a 'CreateCollCatalogIdentifier' passed into
    // 'OpObserverImpl::onCreateCollection()' is valid for an unreplicated collection.
    //
    // While many unreplicated collections are persisted in the catalog, it is also valid to issue
    // 'onCreateCollection()' for a collection not persisted in the local catalog, provided it is
    // unreplicated. One real-world example is a virtual collection - but for simplicity the test
    // generates a local collection as they are unreplicated by default.
    // - 'catalogReplicationEnabled': Whether to enable the
    // 'featureFlagReplicateLocalCatalogIdentifiers'.
    // - 'isPersistedInLocalCatalog': Whether or not to simulate the unreplicated collection as a
    // collection persisted in the local catalog.
    void testOnCreateUnreplicatedCollection(bool catalogReplicationEnabled,
                                            bool isPersistedInLocalCatalog) {
        unittest::ServerParameterGuard replicateLocalCatalogInfoController(
            "featureFlagReplicateLocalCatalogIdentifiers", catalogReplicationEnabled);
        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        auto opCtx = cc().makeOperationContext();

        const NamespaceString localNSS = NamespaceString::makeLocalCollection(
            std::string{"unreplicated_local_collection"} + UUID::gen().toString());
        ASSERT_FALSE(localNSS.isReplicated());
        ASSERT_TRUE(repl::ReplicationCoordinator::get(opCtx.get())
                        ->isOplogDisabledFor(opCtx.get(), localNSS));

        boost::optional<CreateCollCatalogIdentifier> catalogIdentifier;
        if (isPersistedInLocalCatalog) {
            catalogIdentifier =
                newCatalogIdentifier(opCtx.get(), localNSS.dbName(), /*includeIdIndexIdent=*/false);
        }

        {
            VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx.get());
            AutoGetCollection autoColl(opCtx.get(), localNSS, MODE_X);
            WriteUnitOfWork wuow(opCtx.get());
            opObserver.onCreateCollection(opCtx.get(),
                                          localNSS,
                                          CollectionOptions{},
                                          /*idIndex=*/BSONObj(),
                                          /*createOpTime=*/repl::OpTime(),
                                          /*createCollCatalogIdentifier=*/catalogIdentifier,
                                          /*fromMigrate=*/false);
            wuow.commit();
        }

        // No oplog entry generated.
        getNOplogEntries(opCtx.get(), 0);
    }
};

TEST_F(OpObserverOnCreateCollectionTest, BasicReplicatedCatalogIdentifiersEnabled) {
    testOnCreateCollBasic(/*catalogReplicationEnabled=*/true);
}
TEST_F(OpObserverOnCreateCollectionTest, BasicReplicatedCatalogIdentifiersDisabled) {
    testOnCreateCollBasic(/*catalogReplicationEnabled=*/false);
}
TEST_F(OpObserverOnCreateCollectionTest,
       BasicReplicatedCatalogIdentifiersEnabledWithTimeseriesParamOff) {
    testOnCreateCollBasic(
        /*catalogReplicationEnabled=*/true, /*viewless=*/true, /*viewlessParam=*/false);
}
TEST_F(OpObserverOnCreateCollectionTest,
       BasicReplicatedCatalogIdentifiersDisabledWithTimeseriesParamOff) {
    testOnCreateCollBasic(
        /*catalogReplicationEnabled=*/false, /*viewless=*/true, /*viewlessParam=*/false);
}
TEST_F(OpObserverOnCreateCollectionTest,
       BasicReplicatedCatalogIdentifiersEnabledWithTimeseriesParamOn) {
    testOnCreateCollBasic(
        /*catalogReplicationEnabled=*/true, /*viewless=*/true, /*viewlessParam=*/true);
}
TEST_F(OpObserverOnCreateCollectionTest,
       BasicReplicatedCatalogIdentifiersDisabledWithTimeseriesParamOn) {
    testOnCreateCollBasic(
        /*catalogReplicationEnabled=*/false, /*viewless=*/true, /*viewlessParam=*/true);
}

TEST_F(OpObserverOnCreateCollectionTest, createCollectionRecordIdsReplicatedFalse) {
    testOnCreateCollRecordIdsReplicated(/*recordIdsReplicated=*/false);
}

TEST_F(OpObserverOnCreateCollectionTest, createCollectionRecordIdsReplicatedTrue) {
    testOnCreateCollRecordIdsReplicated(/*recordIdsReplicated=*/true);
}

// Minimal stub provider whose shouldUseReplicatedRecordIds() returns true, used to verify that
// the provider takes precedence over the feature flag in the onCreateCollection oplog path.
class StubProviderRequiringReplicatedRecordIds : public rss::StubPersistenceProvider {
public:
    std::string name() const override {
        return "StubProviderRequiringReplicatedRecordIds";
    }
    bool shouldUseReplicatedRecordIds() const override {
        return true;
    }
    bool shouldUseReplicatedCatalogIdentifiers() const override {
        return false;
    }
    bool supportsTableLogging() const override {
        return true;
    }
    const char* getWTMemoryPageMaxForOplogStrValue() const override {
        return "10m";
    }
    bool supportsUnstableCheckpoints() const override {
        return true;
    }
    bool shouldUseOplogWritesForFlowControlSampling() const override {
        return true;
    }
    bool shouldUseReplicatedFastCount() const override {
        return true;
    }
};

// When the provider requires replicated RecordIds, the recordIdsReplicated field must appear in
// the oplog entry even when the feature flag is disabled.
TEST_F(OpObserverOnCreateCollectionTest,
       RecordIdsReplicated_IncludedInOplog_WhenProviderRequiresItWithoutFeatureFlag) {
    unittest::ServerParameterGuard replicateLocalCatalogInfoController(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    // Explicitly leave featureFlagRecordIdsReplicated disabled (default).

    auto opCtxWrapper = cc().makeOperationContext();
    auto opCtx = opCtxWrapper.get();

    rss::ReplicatedStorageService::get(opCtx->getServiceContext())
        .setPersistenceProvider(std::make_unique<StubProviderRequiringReplicatedRecordIds>());

    ASSERT_TRUE(nss.isReplicated());
    auto catalogIdentifier = newCatalogIdentifier(opCtx, nss.dbName(), true);
    CollectionOptions options{.uuid = uuid};

    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    {
        VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx);
        AutoGetCollection autoColl(opCtx, nss, MODE_X);
        WriteUnitOfWork wuow(opCtx);
        opObserver.onCreateCollection(opCtx,
                                      nss,
                                      options,
                                      BSON("v" << 2 << "key" << BSON("_id_" << 1) << "name"
                                               << "_id_"),
                                      repl::getNextOpTime(opCtx),
                                      catalogIdentifier,
                                      /*fromMigrate=*/false,
                                      false,
                                      /*recordIdsReplicated=*/true);
        wuow.commit();
    }

    const auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
    ASSERT_TRUE(oplogEntry.getObject().hasField("recordIdsReplicated"));
    ASSERT_TRUE(oplogEntry.getObject().getBoolField("recordIdsReplicated"));
}

// When neither the provider nor the feature flag requires RecordIds replication, the
// recordIdsReplicated field must be absent from the oplog entry.
TEST_F(OpObserverOnCreateCollectionTest,
       RecordIdsReplicated_NotIncludedInOplog_WhenNeitherProviderNorFlagEnabled) {
    unittest::ServerParameterGuard replicateLocalCatalogInfoController(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    // Both featureFlagRecordIdsReplicated and provider are at their disabled defaults.

    auto opCtxWrapper = cc().makeOperationContext();
    auto opCtx = opCtxWrapper.get();

    ASSERT_TRUE(nss.isReplicated());
    auto catalogIdentifier = newCatalogIdentifier(opCtx, nss.dbName(), true);
    CollectionOptions options{.uuid = uuid};

    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    {
        VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx);
        AutoGetCollection autoColl(opCtx, nss, MODE_X);
        WriteUnitOfWork wuow(opCtx);
        opObserver.onCreateCollection(opCtx,
                                      nss,
                                      options,
                                      BSON("v" << 2 << "key" << BSON("_id_" << 1) << "name"
                                               << "_id_"),
                                      repl::getNextOpTime(opCtx),
                                      catalogIdentifier,
                                      /*fromMigrate=*/false,
                                      false,
                                      /*recordIdsReplicated=*/true);
        wuow.commit();
    }

    const auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
    ASSERT_FALSE(oplogEntry.getObject().hasField("recordIdsReplicated"));
}

TEST_F(OpObserverOnCreateCollectionTest, ClusteredReplicatedCatalogIdentifiersEnabled) {
    testOnCreateCollClustered(/*catalogReplicationEnabled=*/true);
}
TEST_F(OpObserverOnCreateCollectionTest, ClusteredReplicatedCatalogIdentifiersDisabled) {
    testOnCreateCollClustered(/*catalogReplicationEnabled=*/false);
}

TEST_F(OpObserverOnCreateCollectionTest, CatalogIdentifierForUnreplicatedCollection) {
    testOnCreateUnreplicatedCollection(/*catalogReplicationEnabled=*/true,
                                       /*isPersistedInLocalCatalog=*/true);
    testOnCreateUnreplicatedCollection(/*catalogReplicationEnabled=*/false,
                                       /*isPersistedInLocalCatalog=*/true);
}

TEST_F(OpObserverOnCreateCollectionTest, UnreplicatedCollectionNotInLocalCatalog) {
    testOnCreateUnreplicatedCollection(/*catalogReplicationEnabled=*/true,
                                       /*isPersistedInLocalCatalog=*/false);
    testOnCreateUnreplicatedCollection(/*catalogReplicationEnabled=*/false,
                                       /*isPersistedInLocalCatalog=*/false);
}

using OpObserverOnCreateCollectionTestDeathTest = OpObserverOnCreateCollectionTest;
DEATH_TEST_F(OpObserverOnCreateCollectionTestDeathTest,
             CrashIfNoReplicatedCatalogIdentifier,
             "Missing catalog identifier") {
    // Invariant only enforced when replicated local catalog identifiers are required for
    // replication correctness.
    unittest::ServerParameterGuard replicateLocalCatalogInfoController(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    ASSERT_TRUE(nss.isReplicated());
    VersionContext::FixedOperationFCVRegion fixedOfcvRegion(opCtx.get());
    AutoGetCollection autoColl(opCtx.get(), nss, MODE_X);
    WriteUnitOfWork wuow(opCtx.get());
    opObserver.onCreateCollection(opCtx.get(),
                                  nss,
                                  CollectionOptions{.uuid = UUID::gen()},
                                  /*idIndex=*/
                                  BSON("v" << 2 << "key" << BSON("_id_" << 1) << "name"
                                           << "_id_"),
                                  repl::getNextOpTime(opCtx.get()),
                                  /*createCollCatalogIdentifier=*/boost::none,
                                  /*fromMigrate=*/false);
    wuow.commit();
}

TEST_F(OpObserverTest, StartIndexBuildExpectedOplogEntry) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    UUID indexBuildUUID = UUID::gen();

    auto indexes = makeSpecs(opCtx.get(), {"x", "a"});

    // Write to the oplog.
    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onStartIndexBuild(
            opCtx.get(), nss, uuid, indexBuildUUID, indexes, /*fromMigrate=*/false);
        wunit.commit();
    }

    // Create expected startIndexBuild command.
    BSONObjBuilder startIndexBuildBuilder;
    startIndexBuildBuilder.append("startIndexBuild", nss.coll());
    indexBuildUUID.appendToBuilder(&startIndexBuildBuilder, "indexBuildUUID");
    BSONArrayBuilder indexesArr(startIndexBuildBuilder.subarrayStart("indexes"));
    indexesArr.append(indexes[0].spec);
    indexesArr.append(indexes[1].spec);
    indexesArr.done();
    BSONObj startIndexBuildCmd = startIndexBuildBuilder.done();

    // Ensure the startIndexBuild fields were correctly set.
    auto oplogEntry = getSingleOplogEntry(opCtx.get());
    auto o = oplogEntry.getObjectField("o");
    ASSERT_BSONOBJ_EQ(startIndexBuildCmd, o);
}

TEST_F(OpObserverTest, CommitIndexBuildExpectedOplogEntry) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    UUID indexBuildUUID = UUID::gen();

    auto indexes = makeSpecs(opCtx.get(), {"x", "a"});

    // Write to the oplog.
    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onCommitIndexBuild(
            opCtx.get(), nss, uuid, indexBuildUUID, indexes, {}, /*fromMigrate=*/false);
        opObserver.onCommitIndexBuild(opCtx.get(),
                                      nss,
                                      uuid,
                                      indexBuildUUID,
                                      indexes,
                                      {boost::none, BSON("a" << "value")},
                                      /*fromMigrate=*/false);
        ASSERT_THROWS_CODE(opObserver.onCommitIndexBuild(opCtx.get(),
                                                         nss,
                                                         uuid,
                                                         indexBuildUUID,
                                                         indexes,
                                                         {boost::none},
                                                         /*fromMigrate=*/false),
                           DBException,
                           11084600);
        ASSERT_THROWS_CODE(opObserver.onCommitIndexBuild(opCtx.get(),
                                                         nss,
                                                         uuid,
                                                         indexBuildUUID,
                                                         indexes,
                                                         {boost::none, boost::none, boost::none},
                                                         /*fromMigrate=*/false),
                           DBException,
                           11084600);
        wunit.commit();
    }

    // Create expected commitIndexBuild command.
    BSONObjBuilder commitIndexBuildBuilder;
    commitIndexBuildBuilder.append("commitIndexBuild", nss.coll());
    indexBuildUUID.appendToBuilder(&commitIndexBuildBuilder, "indexBuildUUID");
    BSONArrayBuilder indexesArr(commitIndexBuildBuilder.subarrayStart("indexes"));
    indexesArr.append(indexes[0].spec);
    indexesArr.append(indexes[1].spec);
    indexesArr.done();

    // Ensure the commitIndexBuild fields were correctly set.
    auto oplogEntries = getNOplogEntries(opCtx.get(), 2);
    ASSERT_BSONOBJ_EQ(commitIndexBuildBuilder.asTempObj(), oplogEntries[0].getObjectField("o"));

    BSONArrayBuilder multikeyArrBuilder(commitIndexBuildBuilder.subarrayStart("multikey"));
    multikeyArrBuilder.appendNull();
    multikeyArrBuilder.append(BSON("a" << "value"));
    multikeyArrBuilder.done();

    ASSERT_BSONOBJ_EQ(commitIndexBuildBuilder.asTempObj(), oplogEntries[1].getObjectField("o"));
}

TEST_F(OpObserverTest, AbortIndexBuildExpectedOplogEntry) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    UUID indexBuildUUID = UUID::gen();

    auto specs = makeSpecs(opCtx.get(), {"x", "a"});

    // Write to the oplog.
    Status cause(ErrorCodes::OperationFailed, "index build failed");
    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        auto fromMigrate = false;
        opObserver.onAbortIndexBuild(
            opCtx.get(), nss, uuid, indexBuildUUID, specs, cause, fromMigrate);
        wunit.commit();
    }

    // Create expected abortIndexBuild command.
    BSONObjBuilder abortIndexBuildBuilder;
    abortIndexBuildBuilder.append("abortIndexBuild", nss.coll());
    indexBuildUUID.appendToBuilder(&abortIndexBuildBuilder, "indexBuildUUID");
    BSONArrayBuilder indexesArr(abortIndexBuildBuilder.subarrayStart("indexes"));
    indexesArr.append(specs[0].spec);
    indexesArr.append(specs[1].spec);
    indexesArr.done();
    BSONObjBuilder causeBuilder(abortIndexBuildBuilder.subobjStart("cause"));
    causeBuilder.appendBool("ok", 0);
    cause.serializeErrorToBSON(&causeBuilder);
    causeBuilder.done();
    BSONObj abortIndexBuildCmd = abortIndexBuildBuilder.done();

    // Ensure the abortIndexBuild fields were correctly set.
    auto oplogEntry = getSingleOplogEntry(opCtx.get());
    auto o = oplogEntry.getObjectField("o");
    ASSERT_BSONOBJ_EQ(abortIndexBuildCmd, o);

    // Should be able to extract a Status from the 'cause' field.
    ASSERT_EQUALS(cause, getStatusFromCommandResult(o.getObjectField("cause")));
}

TEST_F(OpObserverTest, checkIsTimeseriesOnReplLogUpdate) {
    unittest::ServerParameterGuard viewlessController(
        "featureFlagCreateViewlessTimeseriesCollections", true);
    unittest::ServerParameterGuard viewlessController2("featureFlagMarkTimeseriesEventsInOplog",
                                                       true);

    NamespaceString curNss = NamespaceString::createNamespaceString_forTest("test.tsColl");

    auto opCtx = cc().makeOperationContext();
    auto tsOptions = TimeseriesOptions("t");
    CreateCommand cmd = CreateCommand(curNss);
    cmd.getCreateCollectionRequest().setTimeseries(std::move(tsOptions));
    uassertStatusOK(createCollection(opCtx.get(), cmd));

    const auto criteria = BSON("_id" << 0 << "data"
                                     << "original"
                                     << "timestamp" << Date_t::now());
    const auto preImageDoc = criteria;
    CollectionUpdateArgs updateArgs{preImageDoc};
    updateArgs.criteria = criteria;
    updateArgs.updatedDoc = BSON("_id" << 0 << "data"
                                       << "original"
                                       << "timestamp" << Date_t::now());
    updateArgs.update = BSON("$set" << BSON("data" << "x"));

    WriteUnitOfWork wuow(opCtx.get());
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    AutoGetCollection autoColl(opCtx.get(), curNss, MODE_X);
    OplogUpdateEntryArgs update(&updateArgs, *autoColl);

    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

    opObserver.onUpdate(opCtx.get(), update);
    wuow.commit();

    auto oplogEntry = getSingleOplogEntry(opCtx.get());
    bool isTimeseries = oplogEntry.getBoolField("isTimeseries");
    ASSERT(isTimeseries);
}

TEST_F(OpObserverTest, checkIsTimeseriesOnReplLogDelete) {
    unittest::ServerParameterGuard viewlessController(
        "featureFlagCreateViewlessTimeseriesCollections", true);
    unittest::ServerParameterGuard viewlessController2("featureFlagMarkTimeseriesEventsInOplog",
                                                       true);
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    NamespaceString curNss = NamespaceString::createNamespaceString_forTest("test.tsColl");
    auto tsOptions = TimeseriesOptions("t");

    CreateCommand cmd = CreateCommand(curNss);
    cmd.getCreateCollectionRequest().setTimeseries(std::move(tsOptions));
    uassertStatusOK(createCollection(opCtx.get(), cmd));

    AutoGetCollection autoColl(opCtx.get(), curNss, MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    OplogDeleteEntryArgs args;
    auto doc = BSON("_id" << 0 << "data"
                          << "original"
                          << "timestamp" << Date_t::now());
    const auto& documentKey = getDocumentKey(*autoColl, doc);
    opObserver.onDelete(opCtx.get(), *autoColl, kUninitializedStmtId, doc, documentKey, args);

    auto oplogEntry = getSingleOplogEntry(opCtx.get());
    wunit.commit();

    bool isTimeseries = oplogEntry.getBoolField("isTimeseries");
    ASSERT(isTimeseries);
}

TEST_F(OpObserverTest, checkIsTimeseriesOnInserts) {
    unittest::ServerParameterGuard viewlessController(
        "featureFlagCreateViewlessTimeseriesCollections", true);
    unittest::ServerParameterGuard viewlessController2("featureFlagMarkTimeseriesEventsInOplog",
                                                       true);

    NamespaceString curNss = NamespaceString::createNamespaceString_forTest("test.tsColl");
    auto opCtx = cc().makeOperationContext();
    auto tsOptions = TimeseriesOptions("t");
    CreateCommand cmd = CreateCommand(curNss);
    cmd.getCreateCollectionRequest().setTimeseries(std::move(tsOptions));
    uassertStatusOK(createCollection(opCtx.get(), cmd));

    const auto criteria = BSON("_id" << 0 << "data"
                                     << "original"
                                     << "timestamp" << Date_t::now());
    std::vector<InsertStatement> insert;
    insert.emplace_back(criteria);

    WriteUnitOfWork wuow(opCtx.get());
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    AutoGetCollection autoColl(opCtx.get(), curNss, MODE_X);

    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver.onInserts(opCtx.get(),
                         *autoColl,
                         insert.begin(),
                         insert.end(),
                         /*recordIds=*/{},
                         /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                         /*defaultFromMigrate=*/false);
    wuow.commit();

    auto oplogEntry = getSingleOplogEntry(opCtx.get());
    bool isTimeseries = oplogEntry.getBoolField("isTimeseries");
    ASSERT(isTimeseries);
}

TEST_F(OpObserverTest, CollModWithCollectionOptionsAndTTLInfo) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();

    // Create 'collMod' command.
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    BSONObj collModCmd = BSON("collMod" << nss.coll() << "validationLevel"
                                        << "off"
                                        << "validationAction"
                                        << "warn"
                                        // We verify that 'onCollMod' ignores this field.
                                        << "index"
                                        << "indexData");

    CollectionOptions oldCollOpts;
    oldCollOpts.validationLevel = ValidationLevelEnum::strict;
    oldCollOpts.validationAction = ValidationActionEnum::error;

    IndexCollModInfo indexInfo;
    indexInfo.expireAfterSeconds = Seconds(10);
    indexInfo.oldExpireAfterSeconds = Seconds(5);
    indexInfo.indexName = "name_of_index";

    // Write to the oplog.
    {
        AutoGetCollection autoColl(opCtx.get(), nss, MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onCollMod(opCtx.get(), nss, uuid, collModCmd, oldCollOpts, indexInfo);
        wunit.commit();
    }

    auto oplogEntry = getSingleOplogEntry(opCtx.get());

    // Ensure that collMod fields were properly added to the oplog entry.
    auto o = oplogEntry.getObjectField("o");
    auto oExpected = BSON(
        "collMod" << nss.coll() << "validationLevel"
                  << "off"
                  << "validationAction"
                  << "warn"
                  << "index"
                  << BSON("name" << indexInfo.indexName << "expireAfterSeconds"
                                 << durationCount<Seconds>(indexInfo.expireAfterSeconds.value())));
    ASSERT_BSONOBJ_EQ(oExpected, o);

    // Ensure that the old collection metadata was saved.
    auto o2 = oplogEntry.getObjectField("o2");
    auto o2Expected =
        BSON("collectionOptions_old"
             << BSON("validationLevel" << idl::serialize(*oldCollOpts.validationLevel)
                                       << "validationAction"
                                       << idl::serialize(*oldCollOpts.validationAction))
             << "indexOptions_old"
             << BSON("expireAfterSeconds"
                     << durationCount<Seconds>(indexInfo.oldExpireAfterSeconds.value())));

    ASSERT_BSONOBJ_EQ(o2Expected, o2);
}

TEST_F(OpObserverTest, CollModWithOnlyCollectionOptions) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();

    // Create 'collMod' command.
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    BSONObj collModCmd = BSON("collMod" << nss.coll() << "validationLevel"
                                        << "off"
                                        << "validationAction"
                                        << "warn");

    CollectionOptions oldCollOpts;
    oldCollOpts.validationLevel = ValidationLevelEnum::strict;
    oldCollOpts.validationAction = ValidationActionEnum::error;

    // Write to the oplog.
    {
        AutoGetCollection autoColl(opCtx.get(), nss, MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onCollMod(opCtx.get(), nss, uuid, collModCmd, oldCollOpts, boost::none);
        wunit.commit();
    }

    auto oplogEntry = getSingleOplogEntry(opCtx.get());

    // Ensure that collMod fields were properly added to oplog entry.
    auto o = oplogEntry.getObjectField("o");
    auto oExpected = collModCmd;
    ASSERT_BSONOBJ_EQ(oExpected, o);

    // Ensure that the old collection metadata was saved and that TTL info is not present.
    auto o2 = oplogEntry.getObjectField("o2");
    auto o2Expected = BSON("collectionOptions_old" << BSON(
                               "validationLevel" << idl::serialize(*oldCollOpts.validationLevel)
                                                 << "validationAction"
                                                 << idl::serialize(*oldCollOpts.validationAction)));

    ASSERT_BSONOBJ_EQ(o2Expected, o2);
}

TEST_F(OpObserverTest, OnUpdateCheckExistenceForDiffInsert) {
    const auto criteria = BSON("_id" << 0);
    // Create a fake preImageDoc; the tested code path does not care about this value.
    const auto preImageDoc = criteria;
    CollectionUpdateArgs updateArgs{preImageDoc};
    updateArgs.criteria = criteria;
    updateArgs.updatedDoc = BSON("_id" << 0 << "data"
                                       << "x");
    updateArgs.update = BSON("$set" << BSON("data" << "x"));
    updateArgs.mustCheckExistenceForInsertOperations = true;

    auto opCtx = cc().makeOperationContext();
    WriteUnitOfWork wuow(opCtx.get());
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    AutoGetCollection autoColl(opCtx.get(), nss, MODE_X);
    OplogUpdateEntryArgs update(&updateArgs, *autoColl);

    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver.onUpdate(opCtx.get(), update);
    wuow.commit();

    auto oplogEntryObj = getSingleOplogEntry(opCtx.get());
    const repl::OplogEntry& entry = assertGet(repl::OplogEntry::parse(oplogEntryObj));

    ASSERT_TRUE(entry.getCheckExistenceForDiffInsert());
}

TEST_F(OpObserverTest, OnDropCollectionReturnsDropOpTime) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();

    // Create 'drop' command.
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    auto dropCmd = BSON("drop" << nss.coll());

    // Write to the oplog.
    repl::OpTime dropOpTime;
    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onDropCollection(opCtx.get(),
                                    nss,
                                    uuid,
                                    0U,
                                    /*markFromMigrate=*/false);
        dropOpTime = OpObserver::Times::get(opCtx.get()).reservedOpTimes.front();
        wunit.commit();
    }

    auto oplogEntry = getSingleOplogEntry(opCtx.get());

    // Ensure that drop fields were properly added to oplog entry.
    auto o = oplogEntry.getObjectField("o");
    auto oExpected = dropCmd;
    ASSERT_BSONOBJ_EQ(oExpected, o);

    // Ensure that the drop optime returned is the same as the last optime in the ReplClientInfo.
    ASSERT_EQUALS(repl::ReplClientInfo::forClient(&cc()).getLastOp(), dropOpTime);
}

TEST_F(OpObserverTest, OnDropCollectionIncludesTenantId) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();

    // Create 'drop' command.
    TenantId tid{TenantId(OID::gen())};
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "test.coll");
    auto dropCmd = BSON("drop" << nss.coll());

    // Write to the oplog.
    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onDropCollection(opCtx.get(),
                                    nss,
                                    uuid,
                                    0U,
                                    /*markFromMigrate=*/false);
        wunit.commit();
    }

    OplogEntry oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx.get())));
    ASSERT_EQUALS(tid, *oplogEntry.getTid());
    ASSERT_EQUALS(nss.getCommandNS(), oplogEntry.getNss());
}

TEST_F(OpObserverTest, OnRenameCollectionReturnsRenameOpTime) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto uuid = UUID::gen();
    auto dropTargetUuid = UUID::gen();
    auto stayTemp = false;
    NamespaceString sourceNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test.foo");
    NamespaceString targetNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test.bar");

    // Write to the oplog.
    repl::OpTime renameOpTime;
    {
        AutoGetDb autoDb(opCtx.get(), sourceNss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onRenameCollection(opCtx.get(),
                                      sourceNss,
                                      targetNss,
                                      uuid,
                                      dropTargetUuid,
                                      0U,
                                      stayTemp,
                                      /*markFromMigrate=*/false,
                                      /*isTimeseries=*/false);
        renameOpTime = OpObserver::Times::get(opCtx.get()).reservedOpTimes.front();
        wunit.commit();
    }

    auto oplogEntry = getSingleOplogEntry(opCtx.get());

    // Ensure that renameCollection fields were properly added to oplog entry.
    ASSERT_EQUALS(uuid, unittest::assertGet(UUID::parse(oplogEntry["ui"])));
    auto o = oplogEntry.getObjectField("o");
    auto oExpected =
        BSON("renameCollection" << sourceNss.ns_forTest() << "to" << targetNss.ns_forTest()
                                << "stayTemp" << stayTemp << "dropTarget" << dropTargetUuid);
    ASSERT_BSONOBJ_EQ(oExpected, o);

    // Ensure that the rename optime returned is the same as the last optime in the ReplClientInfo.
    ASSERT_EQUALS(repl::ReplClientInfo::forClient(&cc()).getLastOp(), renameOpTime);
}

TEST_F(OpObserverTest, OnRenameCollectionIncludesTenantIdFeatureFlagOff) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", false);
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto uuid = UUID::gen();
    auto dropTargetUuid = UUID::gen();
    auto stayTemp = false;
    auto tid{TenantId(OID::gen())};  // rename should not occur across tenants
    NamespaceString sourceNss = NamespaceString::createNamespaceString_forTest(tid, "test.foo");
    NamespaceString targetNss = NamespaceString::createNamespaceString_forTest(tid, "test.bar");

    // Write to the oplog.
    {
        AutoGetDb autoDb(opCtx.get(), sourceNss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onRenameCollection(opCtx.get(),
                                      sourceNss,
                                      targetNss,
                                      uuid,
                                      dropTargetUuid,
                                      0U,
                                      stayTemp,
                                      /*markFromMigrate=*/false,
                                      /*isTimeseries=*/false);
        wunit.commit();
    }

    auto oplogEntryObj = getSingleOplogEntry(opCtx.get());
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));

    // Ensure that renameCollection fields were properly added to oplog entry.
    ASSERT_EQUALS(uuid, unittest::assertGet(UUID::parse(oplogEntryObj["ui"])));
    ASSERT_FALSE(oplogEntry.getTid());
    ASSERT_EQUALS(sourceNss.getCommandNS(), oplogEntry.getNss());

    auto oExpected =
        BSON("renameCollection" << sourceNss.toStringWithTenantId_forTest() << "to"
                                << targetNss.toStringWithTenantId_forTest() << "stayTemp"
                                << stayTemp << "dropTarget" << dropTargetUuid);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntry.getObject());
}

TEST_F(OpObserverTest, OnRenameCollectionIncludesTenantIdFeatureFlagOn) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto uuid = UUID::gen();
    auto dropTargetUuid = UUID::gen();
    auto stayTemp = false;
    auto tid{TenantId(OID::gen())};  // rename should not occur across tenants
    NamespaceString sourceNss = NamespaceString::createNamespaceString_forTest(tid, "test.foo");
    NamespaceString targetNss = NamespaceString::createNamespaceString_forTest(tid, "test.bar");

    // Write to the oplog.
    {
        AutoGetDb autoDb(opCtx.get(), sourceNss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onRenameCollection(opCtx.get(),
                                      sourceNss,
                                      targetNss,
                                      uuid,
                                      dropTargetUuid,
                                      0U,
                                      stayTemp,
                                      /*markFromMigrate=*/false,
                                      /*isTimeseries=*/false);
        wunit.commit();
    }

    auto oplogEntryObj = getSingleOplogEntry(opCtx.get());
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));

    // Ensure that renameCollection fields were properly added to oplog entry.
    ASSERT_EQUALS(uuid, unittest::assertGet(UUID::parse(oplogEntryObj["ui"])));
    ASSERT_EQUALS(tid, *oplogEntry.getTid());
    ASSERT_EQUALS(sourceNss.getCommandNS(), oplogEntry.getNss());

    auto oExpected = BSON("renameCollection" << sourceNss.toString_forTest() << "to"
                                             << targetNss.toString_forTest() << "stayTemp"
                                             << stayTemp << "dropTarget" << dropTargetUuid);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntry.getObject());
}

TEST_F(OpObserverTest, OnRenameCollectionOmitsDropTargetFieldIfDropTargetUuidIsNull) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto uuid = UUID::gen();
    auto stayTemp = true;
    NamespaceString sourceNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test.foo");
    NamespaceString targetNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test.bar");

    // Write to the oplog.
    {
        AutoGetDb autoDb(opCtx.get(), sourceNss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onRenameCollection(opCtx.get(),
                                      sourceNss,
                                      targetNss,
                                      uuid,
                                      {},
                                      0U,
                                      stayTemp,
                                      /*markFromMigrate=*/false,
                                      /*isTimeseries=*/false);
        wunit.commit();
    }

    auto oplogEntry = getSingleOplogEntry(opCtx.get());

    // Ensure that renameCollection fields were properly added to oplog entry.
    ASSERT_EQUALS(uuid, unittest::assertGet(UUID::parse(oplogEntry["ui"])));
    auto o = oplogEntry.getObjectField("o");
    auto oExpected = BSON("renameCollection" << sourceNss.ns_forTest() << "to"
                                             << targetNss.ns_forTest() << "stayTemp" << stayTemp);
    ASSERT_BSONOBJ_EQ(oExpected, o);
}

TEST_F(OpObserverTest, MustBePrimaryToWriteOplogEntries) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    ASSERT_OK(repl::ReplicationCoordinator::get(opCtx.get())
                  ->setFollowerMode(repl::MemberState::RS_SECONDARY));

    Lock::GlobalWrite globalWrite(opCtx.get());
    WriteUnitOfWork wunit(opCtx.get());

    // No-op writes should be prohibited.
    ASSERT_THROWS_CODE(
        opObserver.onOpMessage(opCtx.get(), {}), DBException, ErrorCodes::NotWritablePrimary);
}

TEST_F(OpObserverTest, SingleStatementInsertTestIncludesTenantId) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    std::vector<InsertStatement> insert;
    insert.emplace_back(BSON("_id" << 0 << "data"
                                   << "x"));

    auto opCtx = cc().makeOperationContext();
    WriteUnitOfWork wuow(opCtx.get());
    AutoGetCollection autoColl(opCtx.get(), nss, MODE_IX);

    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver.onInserts(opCtx.get(),
                         *autoColl,
                         insert.begin(),
                         insert.end(),
                         /*recordIds=*/{},
                         /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                         /*defaultFromMigrate=*/false);
    wuow.commit();

    auto oplogEntryObj = getSingleOplogEntry(opCtx.get());
    const repl::OplogEntry& entry = assertGet(repl::OplogEntry::parse(oplogEntryObj));

    ASSERT_EQ(nss, entry.getNss());
    ASSERT(nss.tenantId().has_value());

    ASSERT_EQ(*nss.tenantId(), *entry.getTid());
    ASSERT_EQ(uuid, *entry.getUuid());
}

TEST_F(OpObserverTest, SingleStatementUpdateTestIncludesTenantId) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    const auto criteria = BSON("_id" << 0);
    // Create a fake preImageDoc; the tested code path does not care about this value.
    const auto preImageDoc = criteria;
    CollectionUpdateArgs updateArgs{preImageDoc};
    updateArgs.criteria = criteria;
    updateArgs.updatedDoc = BSON("_id" << 0 << "data"
                                       << "x");
    updateArgs.update = BSON("$set" << BSON("data" << "x"));

    auto opCtx = cc().makeOperationContext();
    WriteUnitOfWork wuow(opCtx.get());
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    AutoGetCollection autoColl(opCtx.get(), nss, MODE_X);
    OplogUpdateEntryArgs update(&updateArgs, *autoColl);

    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver.onUpdate(opCtx.get(), update);
    wuow.commit();

    auto oplogEntryObj = getSingleOplogEntry(opCtx.get());
    const repl::OplogEntry& entry = assertGet(repl::OplogEntry::parse(oplogEntryObj));

    ASSERT(nss.tenantId().has_value());
    ASSERT_EQ(*nss.tenantId(), *entry.getTid());
    ASSERT_EQ(nss, entry.getNss());
    ASSERT_EQ(uuid, *entry.getUuid());
}

TEST_F(OpObserverTest, SingleStatementDeleteTestIncludesTenantId) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    auto opCtx = cc().makeOperationContext();
    WriteUnitOfWork wuow(opCtx.get());
    AutoGetCollection locks(opCtx.get(), nss, MODE_IX);

    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    OplogDeleteEntryArgs deleteEntryArgs;
    auto doc = BSON("_id" << 0);
    const auto& documentKey = getDocumentKey(*locks, doc);
    opObserver.onDelete(
        opCtx.get(), *locks, kUninitializedStmtId, doc, documentKey, deleteEntryArgs);
    wuow.commit();

    auto oplogEntryObj = getSingleOplogEntry(opCtx.get());
    const repl::OplogEntry& entry = assertGet(repl::OplogEntry::parse(oplogEntryObj));

    ASSERT(nss.tenantId().has_value());
    ASSERT_EQ(nss, entry.getNss());
    ASSERT_EQ(*nss.tenantId(), *entry.getTid());
    ASSERT_EQ(uuid, *entry.getUuid());
}

TEST_F(OpObserverTest, EntriesIncludeVersionContextDecoration) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    // (Generic FCV reference): used for testing, should exist across LTS binary versions
    auto expectedVCtx = VersionContext{multiversion::GenericFCV::kLastContinuous};
    auto dbName = DatabaseName::createDatabaseName_forTest(boost::none, "test");

    // Write to the oplog.
    {
        VersionContext::ScopedSetDecoration scopedVersionContext(opCtx.get(), expectedVCtx);
        AutoGetDb autoDb(opCtx.get(), dbName, MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onDropDatabase(opCtx.get(), dbName, /*markFromMigrate=*/false);
        wunit.commit();
    }

    // Ensure that the versionContext field was correctly set.
    auto oplogEntry = getSingleOplogEntry(opCtx.get());
    auto vCtxBSON = oplogEntry.getObjectField(repl::OplogEntryBase::kVersionContextFieldName);
    ASSERT_BSONOBJ_EQ(vCtxBSON, expectedVCtx.toBSON());
}

TEST_F(OpObserverTest, TruncateRangeIsReplicated) {
    auto opCtxWrapper = cc().makeOperationContext();
    auto opCtx = opCtxWrapper.get();
    reset(opCtx, clusteredNss);

    AutoGetCollection autoColl(opCtx, clusteredNss, MODE_IX);

    opObserverRegistry()->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

    {
        // Tests that truncateRange() does not throw in unreplicated mode
        repl::UnreplicatedWritesBlock uwb(opCtx);
        WriteUnitOfWork wuow(opCtx);
        // featureFlagUseReplicatedTruncatesForDeletions is ignored
        {
            unittest::ServerParameterGuard featureFlagScope{
                "featureFlagUseReplicatedTruncatesForDeletions", true};
            collection_internal::truncateRange(
                opCtx, *autoColl, RecordId("a"), RecordId("b"), 1, 1);
        }
        {
            unittest::ServerParameterGuard featureFlagScope{
                "featureFlagUseReplicatedTruncatesForDeletions", false};
            collection_internal::truncateRange(
                opCtx, *autoColl, RecordId("a"), RecordId("b"), 1, 1);
        }
        wuow.commit();
        // No oplog entry generated.
        getNOplogEntries(opCtx, 0);
    }

    {
        // Tests that with feature flag disabled, the OpObserver would throw
        unittest::ServerParameterGuard featureFlagScope{
            "featureFlagUseReplicatedTruncatesForDeletions", false};
        WriteUnitOfWork wuow(opCtx);
        ASSERT_THROWS_CODE(collection_internal::truncateRange(
                               opCtx, *autoColl, RecordId("a"), RecordId("b"), 1, 1),
                           DBException,
                           ErrorCodes::IllegalOperation);
        wuow.commit();
        // No oplog entry generated.
        getNOplogEntries(opCtx, 0);
    }

    {
        unittest::ServerParameterGuard featureFlagScope{
            "featureFlagUseReplicatedTruncatesForDeletions", true};
        WriteUnitOfWork wuow(opCtx);
        collection_internal::truncateRange(opCtx, *autoColl, RecordId("a"), RecordId("b"), 1, 1);
        wuow.commit();
    }

    const auto oplogEntryBSON = getSingleOplogEntry(opCtx);
    const auto oplogEntry = assertGet(OplogEntry::parse(oplogEntryBSON));

    ASSERT(oplogEntry.isCommand());
    ASSERT_EQ(oplogEntry.getNss().db_forTest(), clusteredNss.db_forTest());
    ASSERT_EQ(oplogEntry.getNss().coll(), "$cmd");
    ASSERT_EQ(oplogEntry.getUuid(), autoColl->uuid());

    const auto& o = oplogEntry.getObject();
    // truncate range oplog entries include the db name in the namespace string
    TruncateRangeOplogEntry objectEntry(autoColl->ns(), RecordId("a"), RecordId("b"), 1, 1);
    ASSERT_BSONOBJ_EQ(o, objectEntry.toBSON());
}

TEST_F(OpObserverTest, CheckHashExistsOnInsertWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata = insertAndGetSizeMetadata(opCtx, rridNss, doc, {RecordId(1)});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
    EXPECT_FALSE(sizeMetadata->getSz().has_value());
}

// The override only skips verification on the applier, so the hash is still emitted.
TEST_F(OpObserverTest, CheckHashExistsOnInsertWithValidationOverride) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    unittest::ServerParameterGuard disableValidation{"disableContinuousInternodeValidation", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata = insertAndGetSizeMetadata(opCtx, rridNss, doc, {RecordId(1)});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
}

TEST_F(OpObserverTest, CheckHashMatchesItsOwnDocumentOnMultiDocumentInsert) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const std::vector<BSONObj> docs = {BSON("_id" << 0 << "data" << "x"),
                                       BSON("_id" << 1 << "data" << "yy"),
                                       BSON("_id" << 2 << "data" << "zzz")};
    const auto sizeMetadata =
        insertManyAndGetSizeMetadata(opCtx, rridNss, docs, {RecordId(1), RecordId(2), RecordId(3)});
    ASSERT_EQ(sizeMetadata.size(), docs.size());
    for (size_t i = 0; i < docs.size(); i++) {
        ASSERT(sizeMetadata[i]) << "no size metadata for document " << i;
        ASSERT(sizeMetadata[i]->getH()) << "no hash for document " << i;
        EXPECT_EQ(*sizeMetadata[i]->getH(), repl::computeDocValidationHash(docs[i]));
    }
}

TEST_F(OpObserverTest, CheckHashDoesNotExistOnInsertWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(insertAndGetSizeMetadata(opCtx, nss, doc, {}).has_value());
}

// Hash emission follows the collection, not whether the write happened to pass a record id.
TEST_F(OpObserverTest, CheckHashDoesNotExistOnInsertWithRecordIdWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata = insertAndGetSizeMetadata(opCtx, nss, doc, {RecordId(1)});
    EXPECT_FALSE(sizeMetadata && sizeMetadata->getH());
}

TEST_F(OpObserverTest, CheckHashDoesNotExistOnInsertWithoutFlag) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(insertAndGetSizeMetadata(opCtx, rridNss, doc, {RecordId(1)}).has_value());
}

TEST_F(OpObserverTest, CheckHashExistsOnUpdateWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const auto sizeMetadata = updateAndGetSizeMetadata(opCtx,
                                                       rridNss,
                                                       kPreImageDoc,
                                                       kUpdate,
                                                       kUpdatedDoc,
                                                       RecordId(1),
                                                       /*replicatedSizeDelta=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeUpdateValidationHash(kPreImageDoc, kUpdatedDoc));
    EXPECT_FALSE(sizeMetadata->getSz().has_value());
}

TEST_F(OpObserverTest, CheckHashDoesNotExistOnUpdateWithoutFlag) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    EXPECT_FALSE(updateAndGetSizeMetadata(
                     opCtx, rridNss, kPreImageDoc, kUpdate, kUpdatedDoc, RecordId(1), {})
                     .has_value());
}

TEST_F(OpObserverTest, CheckHashDoesNotExistOnUpdateWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    EXPECT_FALSE(
        updateAndGetSizeMetadata(opCtx, nss, kPreImageDoc, kUpdate, kUpdatedDoc, RecordId{}, {})
            .has_value());
}

TEST_F(OpObserverTest, CheckHashExistsOnDeleteWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata =
        deleteAndGetSizeMetadata(opCtx, rridNss, doc, RecordId(1), /*replicatedSizeDelta=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
    EXPECT_FALSE(sizeMetadata->getSz().has_value());
}

TEST_F(OpObserverTest, CheckHashDoesNotExistOnDeleteWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(deleteAndGetSizeMetadata(opCtx, nss, doc, RecordId(), {}).has_value());
}

TEST_F(OpObserverTest, CheckHashDoesNotExistOnDeleteWithoutFlag) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(deleteAndGetSizeMetadata(opCtx, rridNss, doc, RecordId(1), {}).has_value());
}

// A clustered collection has no replicated record ids, but the applier can derive its record ids
// from the documents themselves, so its writes carry a hash all the same.
TEST_F(OpObserverTest, CheckHashExistsOnInsertToClusteredCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, clusteredNss);

    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata = insertAndGetSizeMetadata(opCtx, clusteredNss, doc, /*recordIds=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
}

TEST_F(OpObserverTest, CheckHashExistsOnMultiDocumentInsertToClusteredCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, clusteredNss);

    const std::vector<BSONObj> docs = {BSON("_id" << 0 << "data" << "x"),
                                       BSON("_id" << 1 << "data" << "yy")};
    const auto sizeMetadata =
        insertManyAndGetSizeMetadata(opCtx, clusteredNss, docs, /*recordIds=*/{});
    ASSERT_EQ(sizeMetadata.size(), docs.size());
    for (size_t i = 0; i < docs.size(); i++) {
        ASSERT(sizeMetadata[i]) << "no size metadata for document " << i;
        ASSERT(sizeMetadata[i]->getH()) << "no hash for document " << i;
        EXPECT_EQ(*sizeMetadata[i]->getH(), repl::computeDocValidationHash(docs[i]));
    }
}

TEST_F(OpObserverTest, CheckHashExistsOnUpdateToClusteredCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, clusteredNss);

    const auto sizeMetadata = updateAndGetSizeMetadata(opCtx,
                                                       clusteredNss,
                                                       kPreImageDoc,
                                                       kUpdate,
                                                       kUpdatedDoc,
                                                       RecordId{},
                                                       /*replicatedSizeDelta=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeUpdateValidationHash(kPreImageDoc, kUpdatedDoc));
}

TEST_F(OpObserverTest, CheckHashExistsOnDeleteFromClusteredCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, clusteredNss);

    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata =
        deleteAndGetSizeMetadata(opCtx, clusteredNss, doc, RecordId{}, /*replicatedSizeDelta=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
}

// A time-series collection is clustered on its bucket documents' OID '_id', so the writes the
// bucket catalog makes on its behalf carry a hash like any other clustered collection's.
TEST_F(OpObserverTest, CheckHashExistsOnInsertToTimeseriesBucketCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, timeseriesNss);

    const BSONObj bucket = BSON("_id" << OID::gen() << "control" << BSON("version" << 1) << "data"
                                      << BSON("t" << BSON("0" << Date_t())));
    const auto sizeMetadata =
        insertAndGetSizeMetadata(opCtx, timeseriesNss, bucket, /*recordIds=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(bucket));
}

// Appending a measurement to an open bucket is an update, and its hash covers both images.
TEST_F(OpObserverTest, CheckHashExistsOnUpdateToTimeseriesBucketCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, timeseriesNss);

    const OID bucketId = OID::gen();
    const BSONObj preImage = BSON("_id" << bucketId << "data" << BSON("x" << BSON("0" << 10)));
    const BSONObj postImage =
        BSON("_id" << bucketId << "data" << BSON("x" << BSON("0" << 10 << "1" << 20)));
    const auto sizeMetadata = updateAndGetSizeMetadata(opCtx,
                                                       timeseriesNss,
                                                       preImage,
                                                       kUpdate,
                                                       postImage,
                                                       RecordId{},
                                                       /*replicatedSizeDelta=*/{});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeUpdateValidationHash(preImage, postImage));
}

// An implicitly replicated collection replicates only a subset of its writes and each node derives
// the rest for itself, so its documents are allowed to differ between nodes.
TEST_F(OpObserverTest, CheckHashDoesNotExistForImplicitlyReplicatedClusteredCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, implicitlyReplicatedClusteredNss);

    // Otherwise the exclusion under test would be doing nothing.
    ASSERT_TRUE(implicitlyReplicatedClusteredNss.isImplicitlyReplicated());
    {
        AutoGetCollection autoColl(opCtx, implicitlyReplicatedClusteredNss, MODE_IS);
        ASSERT_TRUE(clustered_util::isClusteredOnId(autoColl->getClusteredInfo()));
    }

    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(
        insertAndGetSizeMetadata(opCtx, implicitlyReplicatedClusteredNss, doc, /*recordIds=*/{})
            .has_value());
}

// A replicated delete on such a collection is the case that would actually fassert a secondary:
// config.transactions writes its records unreplicated but replicates its reaping deletes.
TEST_F(OpObserverTest, CheckHashDoesNotExistOnDeleteFromImplicitlyReplicatedClusteredCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, implicitlyReplicatedClusteredNss);

    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(deleteAndGetSizeMetadata(opCtx,
                                          implicitlyReplicatedClusteredNss,
                                          doc,
                                          RecordId{},
                                          /*replicatedSizeDelta=*/{})
                     .has_value());
}

// Resharding's temporary collection keeps its UUID through the rename onto the source namespace,
// and the fast count store is keyed by UUID, so suppressing its hashes would leave every resharded
// collection permanently without one. The applier skips verifying it; emission must not skip it.
TEST_F(OpObserverTest, CheckHashExistsForTemporaryReshardingCollection) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    reset(opCtx, tempReshardingNss);

    ASSERT_TRUE(tempReshardingNss.isTemporaryReshardingCollection());

    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata =
        insertAndGetSizeMetadata(opCtx, tempReshardingNss, doc, {RecordId(1)});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
}

TEST_F(OpObserverTest, CheckSizeExistsWithoutHashOnInsert) {
    unittest::ServerParameterGuard fastCountScope{"featureFlagReplicatedFastCount", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata = insertAndGetSizeMetadata(opCtx, nss, doc, {RecordId(1)});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getSz());
    EXPECT_EQ(*sizeMetadata->getSz(), doc.objsize());
    EXPECT_FALSE(sizeMetadata->getH().has_value());
}

TEST_F(OpObserverTest, CheckSizeExistsWithoutHashOnUpdate) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const auto sizeMetadata = updateAndGetSizeMetadata(
        opCtx, nss, kPreImageDoc, kUpdate, kUpdatedDoc, RecordId(1), /*replicatedSizeDelta=*/10);
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getSz());
    EXPECT_EQ(*sizeMetadata->getSz(), 10);
    EXPECT_FALSE(sizeMetadata->getH().has_value());
}

TEST_F(OpObserverTest, CheckSizeExistsWithoutHashOnDelete) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata =
        deleteAndGetSizeMetadata(opCtx, nss, doc, RecordId(1), /*replicatedSizeDelta=*/10);
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getSz());
    EXPECT_EQ(*sizeMetadata->getSz(), 10);
    EXPECT_FALSE(sizeMetadata->getH().has_value());
}

TEST_F(OpObserverTest, CheckSizeAndHashExistTogetherOnInsert) {
    unittest::ServerParameterGuard fastCountScope{"featureFlagReplicatedFastCount", true};
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata = insertAndGetSizeMetadata(opCtx, rridNss, doc, {RecordId(1)});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getSz());
    EXPECT_EQ(*sizeMetadata->getSz(), doc.objsize());
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
}

TEST_F(OpObserverTest, CheckSizeAndHashExistTogetherOnUpdate) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const auto sizeMetadata = updateAndGetSizeMetadata(opCtx,
                                                       rridNss,
                                                       kPreImageDoc,
                                                       kUpdate,
                                                       kUpdatedDoc,
                                                       RecordId(1),
                                                       /*replicatedSizeDelta=*/10);
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getSz());
    EXPECT_EQ(*sizeMetadata->getSz(), 10);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeUpdateValidationHash(kPreImageDoc, kUpdatedDoc));
}

TEST_F(OpObserverTest, CheckSizeAndHashExistTogetherOnDelete) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata =
        deleteAndGetSizeMetadata(opCtx, rridNss, doc, RecordId(1), /*replicatedSizeDelta=*/10);
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getSz());
    EXPECT_EQ(*sizeMetadata->getSz(), 10);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), repl::computeDocValidationHash(doc));
}

TEST_F(OpObserverTest, CheckSizeMetadataDoesNotExistOnInsertToIneligibleNamespace) {
    unittest::ServerParameterGuard fastCountScope{"featureFlagReplicatedFastCount", true};
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(insertAndGetSizeMetadata(
                     opCtx, NamespaceString::kSessionTransactionsTableNamespace, doc, {RecordId(1)})
                     .has_value());
}

TEST_F(OpObserverTest, CheckSizeMetadataDoesNotExistOnUpdateToIneligibleNamespace) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const auto sizeMetadata =
        updateAndGetSizeMetadata(opCtx,
                                 NamespaceString::kSessionTransactionsTableNamespace,
                                 kPreImageDoc,
                                 kUpdate,
                                 kUpdatedDoc,
                                 RecordId(1),
                                 /*replicatedSizeDelta=*/10);
    EXPECT_FALSE(sizeMetadata.has_value());
}

TEST_F(OpObserverTest, CheckSizeMetadataDoesNotExistOnDeleteToIneligibleNamespace) {
    auto opCtxWrapper = cc().makeOperationContext();
    OperationContext* opCtx = opCtxWrapper.get();
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const auto sizeMetadata =
        deleteAndGetSizeMetadata(opCtx,
                                 NamespaceString::kSessionTransactionsTableNamespace,
                                 doc,
                                 RecordId(1),
                                 /*replicatedSizeDelta=*/10);
    EXPECT_FALSE(sizeMetadata.has_value());
}

/**
 * Test fixture for testing OpObserver behavior specific to the SessionCatalog.
 */
class OpObserverSessionCatalogRollbackTest : public OpObserverTest {
public:
    void setUp() override {
        OpObserverTest::setUp();

        auto opCtx = cc().makeOperationContext();
    }

    /**
     * Simulate a new write occurring on given session with the given transaction number and
     * statement id.
     */
    void simulateSessionWrite(OperationContext* opCtx,
                              TransactionParticipant::Participant txnParticipant,
                              NamespaceString nss,
                              TxnNumber txnNum,
                              StmtId stmtId) {
        txnParticipant.beginOrContinue(opCtx,
                                       {txnNum},
                                       /*autocommit=*/boost::none,
                                       TransactionParticipant::TransactionActions::kNone);

        {
            AutoGetCollection autoColl(opCtx, nss, MODE_IX);
            WriteUnitOfWork wuow(opCtx);
            auto opTime = repl::OpTime(Timestamp(10, 1), 1);  // Dummy timestamp.
            SessionTxnRecord sessionTxnRecord;
            sessionTxnRecord.setSessionId(*opCtx->getLogicalSessionId());
            sessionTxnRecord.setTxnNum(txnNum);
            sessionTxnRecord.setLastWriteOpTime(opTime);
            sessionTxnRecord.setLastWriteDate(Date_t::now());
            txnParticipant.onWriteOpCompletedOnPrimary(opCtx, {stmtId}, sessionTxnRecord);
            wuow.commit();
        }
    }
};

TEST_F(OpObserverSessionCatalogRollbackTest,
       OnRollbackDoesntInvalidateSessionCatalogIfNoSessionOpsRolledBack) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB", "testColl");

    auto sessionId = makeLogicalSessionIdForTest();

    const TxnNumber txnNum = 0;
    const StmtId stmtId = 1000;

    auto mongoDSessionCatalog = MongoDSessionCatalog::get(getServiceContext());
    {
        auto opCtx = cc().makeOperationContext();
        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNum);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx.get());
        auto txnParticipant = TransactionParticipant::get(opCtx.get());
        txnParticipant.refreshFromStorageIfNeeded(opCtx.get());

        // Simulate a write occurring on that session
        simulateSessionWrite(opCtx.get(), txnParticipant, nss, txnNum, stmtId);

        // Check that the statement executed
        ASSERT(txnParticipant.checkStatementExecuted(opCtx.get(), stmtId));
    }

    // Because there are no sessions to rollback, the OpObserver should not invalidate the in-memory
    // session state, so the check after this should still succeed.
    {
        auto opCtx = cc().makeOperationContext();

        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        OpObserver::RollbackObserverInfo rbInfo;
        opObserver.onReplicationRollback(opCtx.get(), rbInfo);
    }

    {
        auto opCtx = cc().makeOperationContext();
        opCtx->setLogicalSessionId(sessionId);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx.get());
        auto txnParticipant = TransactionParticipant::get(opCtx.get());
        ASSERT(txnParticipant.checkStatementExecuted(opCtx.get(), stmtId));
    }
}

TEST_F(OpObserverTest, MultipleOnDelete) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    AutoGetCollection autoColl(opCtx.get(), nss3, MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    OplogDeleteEntryArgs args;
    auto doc = BSON("_id" << 1);
    const auto& documentKey = getDocumentKey(*autoColl, doc);
    opObserver.onDelete(opCtx.get(), *autoColl, kUninitializedStmtId, doc, documentKey, args);
    opObserver.onDelete(opCtx.get(), *autoColl, kUninitializedStmtId, doc, documentKey, args);
}

using OpObserverTestDeathTest = OpObserverTest;
DEATH_TEST_REGEX_F(OpObserverTestDeathTest,
                   NodeCrashesIfShardIdentityDocumentRolledBack,
                   "Fatal assertion.*50712") {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    OpObserver::RollbackObserverInfo rbInfo;
    rbInfo.shardIdentityRolledBack = true;
    opObserver.onReplicationRollback(opCtx.get(), rbInfo);
}

class OpObserverTxnParticipantTest : public OpObserverTest {
public:
    void tearDown() override {
        _sessionCheckout.reset();
        _times.reset();
        _opCtx.reset();

        OpObserverTest::tearDown();
    }

    void setUpObserverContext() {
        _opCtx = cc().makeOperationContext();
        _times.emplace(opCtx());
    }

    void setUpRetryableWrite() {
        beginRetryableWriteWithTxnNumber(opCtx(), txnNum(), _sessionCheckout);
        _txnParticipant.emplace(TransactionParticipant::get(opCtx()));
    }

    void setUpNonRetryableTransaction() {
        beginNonRetryableTransactionWithTxnNumber(opCtx(), txnNum(), _sessionCheckout);
        _txnParticipant.emplace(TransactionParticipant::get(opCtx()));
    }

    void setUpRetryableInternalTransaction() {
        beginRetryableInternalTransactionWithTxnNumber(opCtx(), txnNum(), _sessionCheckout);
        _txnParticipant.emplace(TransactionParticipant::get(opCtx()));
    }

protected:
    Session* session() {
        return OperationContextSession::get(opCtx());
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    TxnNumber& txnNum() {
        return _txnNum;
    }

    TransactionParticipant::Participant& txnParticipant() {
        return *_txnParticipant;
    }

    std::vector<OplogSlot> prepareTransaction(size_t numberOfPrePostImagesToWrite = 0) {
        auto txnOps = txnParticipant().retrieveCompletedTransactionOperations(opCtx());
        auto currentTime = Date_t::now();
        auto applyOpsAssignment =
            txnOps->getApplyOpsInfo(getMaxNumberOfTransactionOperationsInSingleOplogEntry(),
                                    getMaxSizeOfTransactionOperationsInSingleOplogEntryBytes(),
                                    /*prepare=*/true);
        auto reservedSlots =
            reserveOpTimesInSideTransaction(opCtx(), applyOpsAssignment.numberOfOplogSlotsRequired);
        const auto& prepareOpTime = reservedSlots.back();
        txnParticipant().transitionToPreparedforTest(opCtx(), prepareOpTime);
        opObserver().preTransactionPrepare(
            opCtx(), reservedSlots, *txnOps, applyOpsAssignment, currentTime);
        shard_role_details::getRecoveryUnit(opCtx())->setPrepareTimestamp(
            prepareOpTime.getTimestamp());

        // Don't write oplog entry on secondaries.
        if (opCtx()->writesAreReplicated()) {
            auto opCtxForPrepare = opCtx();
            TransactionParticipant::SideTransactionBlock sideTxn(opCtxForPrepare);

            writeConflictRetry(
                opCtxForPrepare, "onTransactionPrepare", NamespaceString::kRsOplogNamespace, [&] {
                    WriteUnitOfWork wuow(opCtxForPrepare);
                    opObserver().onTransactionPrepare(opCtxForPrepare,
                                                      reservedSlots,
                                                      *txnOps,
                                                      applyOpsAssignment,
                                                      numberOfPrePostImagesToWrite,
                                                      currentTime);
                    wuow.commit();
                });
        }

        opObserver().postTransactionPrepare(opCtx(), reservedSlots, *txnOps);
        return reservedSlots;
    }

private:
    class ExposeOpObserverTimes : public OpObserver {
    public:
        typedef OpObserver::ReservedTimes ReservedTimes;
    };

    ServiceContext::UniqueOperationContext _opCtx;

    boost::optional<ExposeOpObserverTimes::ReservedTimes> _times;
    boost::optional<TransactionParticipant::Participant> _txnParticipant;

    std::unique_ptr<MongoDSessionCatalog::Session> _sessionCheckout;
    TxnNumber _txnNum = 0;
};

/**
 * Test fixture for testing OpObserver behavior specific to multi-document transactions.
 */

class OpObserverTransactionTest : public OpObserverTxnParticipantTest {
protected:
    void setUp() override {
        OpObserverTxnParticipantTest::setUp();
        setUpObserverContext();
        OpObserverTxnParticipantTest::setUpNonRetryableTransaction();
    }

    void checkSessionAndTransactionFields(const BSONObj& oplogEntry) {
        ASSERT_BSONOBJ_EQ(session()->getSessionId().toBSON(), oplogEntry.getObjectField("lsid"));
        ASSERT_EQ(*opCtx()->getTxnNumber(), oplogEntry.getField("txnNumber").safeNumberLong());
    }
    void checkCommonFields(const BSONObj& oplogEntry) {
        ASSERT_EQ("c"sv, oplogEntry.getStringField("op"));
        ASSERT_EQ("admin.$cmd"sv, oplogEntry.getStringField("ns"));
        checkSessionAndTransactionFields(oplogEntry);
    }

    void assertTxnRecord(TxnNumber txnNum,
                         repl::OpTime opTime,
                         boost::optional<DurableTxnStateEnum> txnState,
                         boost::optional<Timestamp> prepareTs = boost::none,
                         boost::optional<size_t> numAffectedNamespaces = boost::none) {
        auto txnRecord = getTxnRecord();
        ASSERT_EQ(session()->getSessionId(), txnRecord.getSessionId());
        ASSERT_EQ(txnNum, txnRecord.getTxnNum());
        ASSERT(txnRecord.getState() == txnState);
        ASSERT_EQ(txnState != boost::none, txnRecord.getState().has_value());

        auto txnParticipant = TransactionParticipant::get(opCtx());
        if (!opTime.isNull()) {
            ASSERT_EQ(opTime, txnRecord.getLastWriteOpTime());
            ASSERT_EQ(opTime, txnParticipant.getLastWriteOpTime());
        } else {
            ASSERT_EQ(txnRecord.getLastWriteOpTime(), txnParticipant.getLastWriteOpTime());
        }

        if (prepareTs) {
            ASSERT_EQ(txnRecord.getLastWriteOpTime().getTimestamp(), *prepareTs);
        }

        if (numAffectedNamespaces) {
            ASSERT(txnRecord.getAffectedNamespaces());
            ASSERT_EQ(txnRecord.getAffectedNamespaces()->size(), *numAffectedNamespaces);
        } else {
            ASSERT(!txnRecord.getAffectedNamespaces());
        }
    }

    SessionTxnRecord getTxnRecord() {
        DBDirectClient client(opCtx());
        FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
        findRequest.setFilter(BSON("_id" << session()->getSessionId().toBSON()));
        auto cursor = client.find(std::move(findRequest));
        ASSERT(cursor && cursor->more());
        auto record = SessionTxnRecord::parse(cursor->next(), IDLParserContext("getTxnRecord"));
        ASSERT(!cursor->more());
        return record;
    }

    void assertNoTxnRecord() {
        DBDirectClient client(opCtx());
        FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
        findRequest.setFilter(BSON("_id" << session()->getSessionId().toBSON()));
        auto cursor = client.find(std::move(findRequest));
        ASSERT(cursor);
        ASSERT(!cursor->more());
    }

    void assertTxnRecordStartOpTime(boost::optional<repl::OpTime> startOpTime) {
        DBDirectClient client(opCtx());
        FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
        findRequest.setFilter(BSON("_id" << session()->getSessionId().toBSON()));
        auto cursor = client.find(std::move(findRequest));
        ASSERT(cursor);
        ASSERT(cursor->more());

        auto txnRecordObj = cursor->next();
        auto txnRecord =
            SessionTxnRecord::parse(txnRecordObj, IDLParserContext("SessionEntryWritten"));
        ASSERT(!cursor->more());
        ASSERT_EQ(session()->getSessionId(), txnRecord.getSessionId());
        if (!startOpTime) {
            ASSERT(!txnRecord.getStartOpTime());
        } else {
            ASSERT(txnRecord.getStartOpTime());
            ASSERT_EQ(*startOpTime, *txnRecord.getStartOpTime());
        }
    }

    // Performs a transactional insert and returns the SingleOpSizeMetadata from the inner oplog
    // entry.
    boost::optional<SingleOpSizeMetadata> txnInsertAndGetSizeMetadata(
        const NamespaceString& ns, const BSONObj& doc, std::vector<RecordId> recordIds) {
        txnParticipant().unstashTransactionResources(opCtx(), "insert");
        AutoGetCollection autoColl(opCtx(), ns, MODE_IX);
        std::vector<InsertStatement> insert;
        insert.emplace_back(doc);
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               recordIds,
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);
        commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
        auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx())));
        return getSizeMetadataFromOplogEntry(getInnerEntryFromApplyOpsOplogEntry(oplogEntry));
    }

    // Performs a transactional update and returns the SingleOpSizeMetadata from the inner oplog
    // entry.
    boost::optional<SingleOpSizeMetadata> txnUpdateAndGetSizeMetadata(const NamespaceString& ns,
                                                                      const BSONObj& preImageDoc,
                                                                      const BSONObj& updatedDoc,
                                                                      RecordId recordId) {
        txnParticipant().unstashTransactionResources(opCtx(), "update");
        AutoGetCollection autoColl(opCtx(), ns, MODE_IX);

        CollectionUpdateArgs updateArgs{preImageDoc};
        updateArgs.criteria = preImageDoc;
        updateArgs.updatedDoc = updatedDoc;
        updateArgs.update = BSON("$set" << updatedDoc);
        updateArgs.replicatedRecordId = recordId;
        OplogUpdateEntryArgs updateEntryArgs(&updateArgs, *autoColl);

        opObserver().onUpdate(opCtx(), updateEntryArgs);
        commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
        auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx())));
        return getSizeMetadataFromOplogEntry(getInnerEntryFromApplyOpsOplogEntry(oplogEntry));
    }

    // Performs a transactional delete and returns the SingleOpSizeMetadata from the inner oplog
    // entry.
    boost::optional<SingleOpSizeMetadata> txnDeleteAndGetSizeMetadata(const NamespaceString& ns,
                                                                      const BSONObj& doc,
                                                                      RecordId replicatedRecordId) {
        txnParticipant().unstashTransactionResources(opCtx(), "delete");
        AutoGetCollection autoColl(opCtx(), ns, MODE_IX);
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        OplogDeleteEntryArgs deleteEntryArgs;
        deleteEntryArgs.replicatedRecordId = replicatedRecordId;
        opObserver().onDelete(
            opCtx(), *autoColl, kUninitializedStmtId, doc, documentKey, deleteEntryArgs);
        commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
        auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx())));
        return getSizeMetadataFromOplogEntry(getInnerEntryFromApplyOpsOplogEntry(oplogEntry));
    }
};

TEST_F(OpObserverTransactionTest, checkIsTimeseriesOnMultiDocTransaction) {
    unittest::ServerParameterGuard viewlessController("featureFlagMarkTimeseriesEventsInOplog",
                                                      true);

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "delete");

    NamespaceString curNss = NamespaceString::createNamespaceString_forTest("test.tsColl");
    WriteUnitOfWork wuow(opCtx());

    auto tsOptions = TimeseriesOptions("t");
    CreateCommand cmd = CreateCommand(curNss);
    cmd.getCreateCollectionRequest().setTimeseries(std::move(tsOptions));
    ASSERT_THROWS_CODE(createCollection(opCtx(), cmd),
                       AssertionException,
                       ErrorCodes::OperationNotSupportedInTransaction);
    wuow.commit();
}

TEST_F(OpObserverTransactionTest, CheckHashExistsOnTransactionInsertWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const CollectionHash expectedHash = repl::computeDocValidationHash(doc);
    const auto sizeMetadata = txnInsertAndGetSizeMetadata(rridNss, doc, {RecordId(1)});
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), expectedHash);
    EXPECT_FALSE(sizeMetadata->getSz().has_value());
}

TEST_F(OpObserverTransactionTest, CheckHashDoesNotExistOnTransactionInsertWithoutFlag) {
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(txnInsertAndGetSizeMetadata(rridNss, doc, {RecordId(1)}).has_value());
}

TEST_F(OpObserverTransactionTest,
       CheckHashDoesNotExistOnTransactionInsertWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(txnInsertAndGetSizeMetadata(nss1, doc, {}).has_value());
}

TEST_F(OpObserverTransactionTest, CheckHashExistsOnTransactionUpdateWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    const CollectionHash expectedHash =
        repl::computeUpdateValidationHash(kPreImageDoc, kUpdatedDoc);
    const auto sizeMetadata =
        txnUpdateAndGetSizeMetadata(rridNss, kPreImageDoc, kUpdatedDoc, RecordId(1));
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), expectedHash);
    EXPECT_FALSE(sizeMetadata->getSz().has_value());
}

TEST_F(OpObserverTransactionTest, CheckHashDoesNotExistOnTransactionUpdateWithoutFlag) {
    EXPECT_FALSE(
        txnUpdateAndGetSizeMetadata(rridNss, kPreImageDoc, kUpdatedDoc, RecordId(1)).has_value());
}

TEST_F(OpObserverTransactionTest,
       CheckHashDoesNotExistOnTransactionUpdateWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    EXPECT_FALSE(
        txnUpdateAndGetSizeMetadata(nss1, kPreImageDoc, kUpdatedDoc, RecordId{}).has_value());
}

TEST_F(OpObserverTransactionTest, CheckHashExistsOnTransactionDeleteWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    const CollectionHash expectedHash = repl::computeDocValidationHash(doc);
    const auto sizeMetadata = txnDeleteAndGetSizeMetadata(rridNss, doc, RecordId(1));
    ASSERT(sizeMetadata);
    ASSERT(sizeMetadata->getH());
    EXPECT_EQ(*sizeMetadata->getH(), expectedHash);
    EXPECT_FALSE(sizeMetadata->getSz().has_value());
}

TEST_F(OpObserverTransactionTest, CheckHashDoesNotExistOnTransactionDeleteWithoutFlag) {
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(txnDeleteAndGetSizeMetadata(rridNss, doc, RecordId(1)).has_value());
}

TEST_F(OpObserverTransactionTest,
       CheckHashDoesNotExistOnTransactionDeleteWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    const BSONObj doc = BSON("_id" << 0 << "data" << "x");
    EXPECT_FALSE(txnDeleteAndGetSizeMetadata(nss1, doc, RecordId()).has_value());
}

TEST_F(OpObserverTransactionTest, TransactionOpsIncludeVersionContext) {
    // (Generic FCV reference): used for testing, should exist across LTS binary versions
    auto expectedVCtx = VersionContext{multiversion::GenericFCV::kLastContinuous};

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    {
        VersionContext::ScopedSetDecoration scopedVersionContext(opCtx(), expectedVCtx);
        AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        std::vector<InsertStatement> inserts = {
            InsertStatement(0, BSON("_id" << 0 << "data" << "x"))};
        opObserver().onInserts(opCtx(),
                               *autoColl1,
                               inserts.begin(),
                               inserts.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
                               /*defaultFromMigrate=*/false);
        commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
        wuow.commit();
    }

    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));

    // The transaction (applyOps) entry itself should have no VersionContext
    ASSERT_EQ(boost::none, oplogEntry.getVersionContext());

    // Ops inside the transaction should have the VersionContext field set
    auto innerOp = getInnerEntryFromApplyOpsOplogEntry(oplogEntry);
    ASSERT_EQ(expectedVCtx, innerOp.getVersionContext());
}


TEST_F(OpObserverTransactionTest, TransactionalPrepareTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));
    inserts1.emplace_back(1,
                          BSON("_id" << 1 << "data"
                                     << "y"));
    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);

    const auto criteria = BSON("_id" << 0);
    // Create a fake preImageDoc; the tested code path does not care about this value.
    const auto preImageDoc = criteria;
    CollectionUpdateArgs updateArgs2{preImageDoc};
    updateArgs2.criteria = criteria;
    updateArgs2.stmtIds = {1};
    updateArgs2.updatedDoc = BSON("_id" << 0 << "data"
                                        << "y");
    updateArgs2.update = BSON("$set" << BSON("data" << "y"));
    OplogUpdateEntryArgs update2(&updateArgs2, *autoColl2);
    opObserver().onUpdate(opCtx(), update2);

    OplogDeleteEntryArgs args;
    auto docToDelete = BSON("_id" << 0 << "data"
                                  << "x");
    const auto& documentKey = getDocumentKey(*autoColl1, docToDelete);
    opObserver().onDelete(opCtx(), *autoColl1, 0, docToDelete, documentKey, args);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    auto o = oplogEntry.getObject();
    auto oExpected = BSON(
        "applyOps" << BSON_ARRAY(
                          BSON("op" << "i"
                                    << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                                    << BSON("_id" << 0 << "data"
                                                  << "x")
                                    << "o2" << BSON("_id" << 0))
                          << BSON("op" << "i"
                                       << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                                       << BSON("_id" << 1 << "data"
                                                     << "y")
                                       << "o2" << BSON("_id" << 1))
                          << BSON("op" << "u"
                                       << "ns" << nss2.toString_forTest() << "ui" << uuid2 << "o"
                                       << BSON("$set" << BSON("data" << "y")) << "o2"
                                       << BSON("_id" << 0))
                          << BSON("op" << "d"
                                       << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                                       << BSON("_id" << 0)))
                   << "prepare" << true);
    ASSERT_BSONOBJ_EQ(oExpected, o);
    ASSERT(oplogEntry.shouldPrepare());
    ASSERT_EQ(oplogEntry.getTimestamp(), prepareOpTime.getTimestamp());

    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverTransactionTest, TransactionalPreparedCommitTest) {
    const auto doc = BSON("_id" << 0 << "data"
                                << "x");
    const auto docKey = BSON("_id" << 0);

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> insert;
    insert.emplace_back(0, doc);

    OplogSlot commitSlot;
    Timestamp prepareTimestamp;
    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);

        auto reservedSlots = prepareTransaction();
        prepareTimestamp = reservedSlots.back().getTimestamp();
        commitSlot = reserveOpTimeInSideTransaction(opCtx());
    }

    // Mimic committing the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();

    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, prepareTimestamp);
    }
    repl::OplogInterfaceLocal oplogInterface(opCtx());
    auto oplogIter = oplogInterface.makeIterator();
    {
        auto oplogEntryObj = unittest::assertGet(oplogIter->next()).first;
        checkCommonFields(oplogEntryObj);
        OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
        auto o = oplogEntry.getObject();
        auto oExpected = BSON("commitTransaction" << 1 << "commitTimestamp" << prepareTimestamp);
        ASSERT_BSONOBJ_EQ(oExpected, o);
        ASSERT_FALSE(oplogEntry.shouldPrepare());
    }

    {
        auto oplogEntryObj = unittest::assertGet(oplogIter->next()).first;
        checkCommonFields(oplogEntryObj);
        OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
        auto o = oplogEntry.getObject();
        auto oExpected =
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << nss.toString_forTest() << "ui"
                                                    << uuid << "o" << doc << "o2" << docKey))
                            << "prepare" << true);
        ASSERT_BSONOBJ_EQ(oExpected, o);
        ASSERT(oplogEntry.shouldPrepare());
    }

    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, oplogIter->next().getStatus());
}

TEST_F(OpObserverTransactionTest, TransactionalPreparedCommitWritesEndOfTransactionScopesTest) {
    const auto doc = BSON("_id" << 0 << "data"
                                << "x");

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> insert;
    insert.emplace_back(0, doc);

    OplogSlot commitSlot;
    Timestamp prepareTimestamp;
    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);

        auto reservedSlots = prepareTransaction();
        prepareTimestamp = reservedSlots.back().getTimestamp();
        commitSlot = reserveOpTimeInSideTransaction(opCtx());
    }

    // The commit command handler stores the metadata the coordinator attached to the commit
    // command on the participant. The floor for the commit entry is its commit timestamp, set on
    // the oplog entry below rather than stored in the metadata.
    EndOfTransactionScopesInfo scopes;
    scopes.setCollectionParticipants(BSON("test.coll" << BSON_ARRAY(0 << 1)));
    scopes.setDatabaseParticipants(BSON("test" << BSON_ARRAY(0 << 1)));
    scopes.setClusterParticipants(std::vector<ShardId>{ShardId("shard0"), ShardId("shard1")});
    scopes.setShardId(ShardId("shard0"));
    txnParticipant.setEndOfTransactionScopes(scopes);

    // Mimic committing the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();

    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, prepareTimestamp);
    }
    repl::OplogInterfaceLocal oplogInterface(opCtx());
    auto oplogIter = oplogInterface.makeIterator();
    {
        auto oplogEntryObj = unittest::assertGet(oplogIter->next()).first;
        checkCommonFields(oplogEntryObj);
        OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
        auto o = oplogEntry.getObject();
        auto oExpected = BSON("commitTransaction" << 1 << "commitTimestamp" << prepareTimestamp
                                                  << "endOfTransactionScopes" << scopes.toBSON());
        ASSERT_BSONOBJ_EQ(oExpected, o);
        ASSERT_FALSE(oplogEntry.shouldPrepare());
    }
}

TEST_F(OpObserverTransactionTest, TransactionalPreparedAbortTest) {
    const auto doc = BSON("_id" << 0 << "data"
                                << "x");
    const auto docKey = BSON("_id" << 0);

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> insert;
    insert.emplace_back(0, doc);

    OplogSlot abortSlot;
    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);

        prepareTransaction();
        abortSlot = reserveOpTimeInSideTransaction(opCtx());
    }

    // Mimic aborting the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onTransactionAbort(opCtx(), abortSlot);
    }
    txnParticipant.transitionToAbortedWithPrepareforTest(opCtx());

    repl::OplogInterfaceLocal oplogInterface(opCtx());
    auto oplogIter = oplogInterface.makeIterator();
    {
        auto oplogEntryObj = unittest::assertGet(oplogIter->next()).first;
        checkCommonFields(oplogEntryObj);
        OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
        auto o = oplogEntry.getObject();
        auto oExpected = BSON("abortTransaction" << 1);
        ASSERT_BSONOBJ_EQ(oExpected, o);
        ASSERT_FALSE(oplogEntry.shouldPrepare());
    }

    {
        auto oplogEntryObj = unittest::assertGet(oplogIter->next()).first;
        checkCommonFields(oplogEntryObj);
        OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
        auto o = oplogEntry.getObject();
        auto oExpected =
            BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                    << "ns" << nss.toString_forTest() << "ui"
                                                    << uuid << "o" << doc << "o2" << docKey))
                            << "prepare" << true);
        ASSERT_BSONOBJ_EQ(oExpected, o);
        ASSERT(oplogEntry.shouldPrepare());
    }

    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, oplogIter->next().getStatus());
}

TEST_F(OpObserverTransactionTest, TransactionalUnpreparedAbortTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> insert;
    insert.emplace_back(0,
                        BSON("_id" << 0 << "data"
                                   << "x"));

    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);

        txnParticipant.transitionToAbortedWithoutPrepareforTest(opCtx());
        opObserver().onTransactionAbort(opCtx(), boost::none);
    }

    // Assert no oplog entries were written.
    repl::OplogInterfaceLocal oplogInterface(opCtx());
    auto oplogIter = oplogInterface.makeIterator();
    ASSERT_EQUALS(ErrorCodes::CollectionIsEmpty, oplogIter->next().getStatus());
}

TEST_F(OpObserverTransactionTest,
       PreparingEmptyTransactionLogsEmptyApplyOpsAndWritesToTransactionTable) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");
    repl::OpTime prepareOpTime;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        auto reservedSlots = prepareTransaction();
        prepareOpTime = reservedSlots.back();
    }
    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    auto o = oplogEntry.getObject();
    auto oExpected = BSON("applyOps" << BSONArray() << "prepare" << true);
    ASSERT_BSONOBJ_EQ(oExpected, o);
    ASSERT(oplogEntry.shouldPrepare());
    const auto startOpTime = oplogEntry.getOpTime();
    ASSERT_EQ(startOpTime.getTimestamp(), prepareOpTime.getTimestamp());
    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());

    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    assertTxnRecordStartOpTime(startOpTime);
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");
}

TEST_F(OpObserverTransactionTest, PreparingTransactionWritesToTransactionTable) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    repl::OpTime prepareOpTime;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        auto reservedSlots = prepareTransaction();
        prepareOpTime = reservedSlots.back();
    }

    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());
    txnParticipant.stashTransactionResources(opCtx());
    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverTransactionTest,
       PreparingTransactionWritesToTransactionTablePreciseCheckpointsSupported) {
    // The default AttachedPersistenceProvider returns false for
    // supportsPreservingPreparedTxnInPreciseCheckpoints(), so the extra precise checkpoint fields
    // won't be written to config.transactions. Override it here to test that we write those extra
    // fields when we support preserving prepared transactions in precise checkpoints.
    class PreciseCheckpointPersistenceProvider : public rss::AttachedPersistenceProvider {
    public:
        bool supportsPreservingPreparedTxnInPreciseCheckpoints() const override {
            return true;
        }
    };
    rss::ReplicatedStorageService::get(opCtx()).setPersistenceProvider(
        std::make_unique<PreciseCheckpointPersistenceProvider>());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    repl::OpTime prepareOpTime;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        auto reservedSlots = prepareTransaction();
        prepareOpTime = reservedSlots.back();
    }

    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());
    txnParticipant.stashTransactionResources(opCtx());
    assertTxnRecord(
        txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared, prepareOpTime.getTimestamp(), 0);
    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverTransactionTest, AbortingUnpreparedTransactionDoesNotWriteToTransactionTable) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    opObserver().onTransactionAbort(opCtx(), boost::none);
    txnParticipant.stashTransactionResources(opCtx());

    // Abort the storage-transaction without calling the OpObserver.
    txnParticipant.shutdown(opCtx());

    assertNoTxnRecord();
}

TEST_F(OpObserverTransactionTest, AbortingPreparedTransactionWritesToTransactionTable) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    OplogSlot abortSlot;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        prepareTransaction();
        abortSlot = reserveOpTimeInSideTransaction(opCtx());
    }

    // Mimic aborting the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onTransactionAbort(opCtx(), abortSlot);
        txnParticipant.transitionToAbortedWithPrepareforTest(opCtx());
    }
    txnParticipant.stashTransactionResources(opCtx());

    // Abort the storage-transaction without calling the OpObserver.
    txnParticipant.shutdown(opCtx());

    assertTxnRecord(txnNum(), {}, DurableTxnStateEnum::kAborted);
}

TEST_F(OpObserverTransactionTest, CommittingUnpreparedNonEmptyTransactionWritesToTransactionTable) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    std::vector<InsertStatement> insert;
    insert.emplace_back(0,
                        BSON("_id" << 0 << "data"
                                   << "x"));

    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);
    }

    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    shard_role_details::getWriteUnitOfWork(opCtx())->commit();

    assertTxnRecord(txnNum(), {}, DurableTxnStateEnum::kCommitted);
}

TEST_F(OpObserverTransactionTest,
       CommittingUnpreparedEmptyTransactionDoesNotWriteToTransactionTableOrOplog) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    txnParticipant.stashTransactionResources(opCtx());

    getNOplogEntries(opCtx(), 0);

    // Abort the storage-transaction without calling the OpObserver.
    txnParticipant.shutdown(opCtx());

    assertNoTxnRecord();
}

TEST_F(OpObserverTransactionTest, CommittingPreparedTransactionWritesToTransactionTable) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    repl::OpTime prepareOpTime;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        auto reservedSlots = prepareTransaction();
        prepareOpTime = reservedSlots.back();
    }

    OplogSlot commitSlot = reserveOpTimeInSideTransaction(opCtx());
    repl::OpTime commitOpTime = commitSlot;
    ASSERT_LTE(prepareOpTime, commitOpTime);

    // Mimic committing the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();

    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, prepareOpTime.getTimestamp());
    }
    assertTxnRecord(txnNum(), commitOpTime, DurableTxnStateEnum::kCommitted);
}

class OpObserverSessionTableTest : public OpObserverTransactionTest {
protected:
    // The in-memory entry must match the row the same operation wrote to config.transactions.
    SessionTable::Record _getRecord() {
        return SessionTableManager::get(getServiceContext())->getRecord(session()->getSessionId());
    }

    void assertEntryMatchesTxnRecord(DurableTxnStateEnum expectedState) {
        const auto entry = _getRecord();
        ASSERT(entry);
        ASSERT(entry->getState() == expectedState);
        ASSERT_BSONOBJ_EQ(getTxnRecord().toBSON(), entry->toBSON());
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagAsyncSessionTablePersistence", true};
};

TEST_F(OpObserverSessionTableTest, CommittingUnpreparedTransactionPublishesCommittedRecord) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> insert;
    insert.emplace_back(0, BSON("_id" << 0));
    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        opObserver().onInserts(opCtx(),
                               *autoColl,
                               insert.begin(),
                               insert.end(),
                               /*recordIds=*/{},
                               /*fromMigrate=*/std::vector<bool>(insert.size(), false),
                               /*defaultFromMigrate=*/false);
    }
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    ASSERT(!_getRecord());
    shard_role_details::getWriteUnitOfWork(opCtx())->commit();

    assertEntryMatchesTxnRecord(DurableTxnStateEnum::kCommitted);
}

TEST_F(OpObserverSessionTableTest, PreparingTransactionPublishesPreparedRecord) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        prepareTransaction();
    }
    txnParticipant.stashTransactionResources(opCtx());

    assertEntryMatchesTxnRecord(DurableTxnStateEnum::kPrepared);
    // Only prepared transactions have a startOpTime.
    ASSERT(_getRecord()->getStartOpTime());

    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverSessionTableTest, CommittingPreparedTransactionPublishesCommittedRecord) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    repl::OpTime prepareOpTime;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        prepareOpTime = prepareTransaction().back();
    }
    OplogSlot commitSlot = reserveOpTimeInSideTransaction(opCtx());

    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, prepareOpTime.getTimestamp());
    }

    assertEntryMatchesTxnRecord(DurableTxnStateEnum::kCommitted);
}

TEST_F(OpObserverSessionTableTest, AbortingPreparedTransactionPublishesAbortedRecord) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "prepareTransaction");

    OplogSlot abortSlot;
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        prepareTransaction();
        abortSlot = reserveOpTimeInSideTransaction(opCtx());
    }

    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onTransactionAbort(opCtx(), abortSlot);
        txnParticipant.transitionToAbortedWithPrepareforTest(opCtx());
    }
    txnParticipant.stashTransactionResources(opCtx());
    txnParticipant.shutdown(opCtx());

    assertEntryMatchesTxnRecord(DurableTxnStateEnum::kAborted);
}

// Parameterized variant of OpObserverTransactionTest that runs the transactional op-observer
// tests with the 'allowEndOfTransaction' server parameter both enabled and disabled. The
// 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag is enabled throughout, because the
// write path requires it in addition to the parameter.
class OpObserverTransactionEndOfTransactionTest : public OpObserverTransactionTest,
                                                  public testing::WithParamInterface<bool> {
private:
    // The write path requires the feature flag in addition to the parameter, so it is enabled for
    // the whole test while the parameter is varied.
    unittest::ServerParameterGuard _featureFlagGuard{
        "featureFlagEndOfTransactionChangeEventSynthesis", true};
};

TEST_P(OpObserverTransactionEndOfTransactionTest, TransactionalInsertTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));
    inserts1.emplace_back(1,
                          BSON("_id" << 1 << "data"
                                     << "y"));
    std::vector<InsertStatement> inserts2;
    inserts2.emplace_back(0,
                          BSON("_id" << 2 << "data"
                                     << "z"));
    inserts2.emplace_back(1,
                          BSON("_id" << 3 << "data"
                                     << "w"));
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);
    opObserver().onInserts(opCtx(),
                           *autoColl2,
                           inserts2.begin(),
                           inserts2.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts2.size(), false),
                           /*defaultFromMigrate=*/false);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    auto o = oplogEntry.getObject();
    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "i"
                           << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                           << BSON("_id" << 0 << "data"
                                         << "x")
                           << "o2" << BSON("_id" << 0))
                 << BSON("op" << "i"
                              << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                              << BSON("_id" << 1 << "data"
                                            << "y")
                              << "o2" << BSON("_id" << 1))
                 << BSON("op" << "i"
                              << "ns" << nss2.toString_forTest() << "ui" << uuid2 << "o"
                              << BSON("_id" << 2 << "data"
                                            << "z")
                              << "o2" << BSON("_id" << 2))
                 << BSON("op" << "i"
                              << "ns" << nss2.toString_forTest() << "ui" << uuid2 << "o"
                              << BSON("_id" << 3 << "data"
                                            << "w")
                              << "o2" << BSON("_id" << 3))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), o);
    ASSERT(!oplogEntry.shouldPrepare());
    ASSERT_FALSE(oplogEntryObj.hasField("prepare"));
}

TEST_P(OpObserverTransactionEndOfTransactionTest, TransactionalInsertTestIncludesTenantId) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));
    inserts1.emplace_back(1,
                          BSON("_id" << 1 << "data"
                                     << "y"));
    std::vector<InsertStatement> inserts2;
    inserts2.emplace_back(0,
                          BSON("_id" << 2 << "data"
                                     << "z"));
    inserts2.emplace_back(1,
                          BSON("_id" << 3 << "data"
                                     << "w"));

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);
    opObserver().onInserts(opCtx(),
                           *autoColl2,
                           inserts2.begin(),
                           inserts2.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts2.size(), false),
                           /*defaultFromMigrate=*/false);

    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    auto o = oplogEntry.getObject();

    auto oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "tid" << nss1.tenantId().value() << "ns"
                                           << nss1.toString_forTest() << "ui" << uuid1 << "o"
                                           << BSON("_id" << 0 << "data"
                                                         << "x")
                                           << "o2" << BSON("_id" << 0))
                                 << BSON("op" << "i"
                                              << "tid" << nss1.tenantId().value() << "ns"
                                              << nss1.toString_forTest() << "ui" << uuid1 << "o"
                                              << BSON("_id" << 1 << "data"
                                                            << "y")
                                              << "o2" << BSON("_id" << 1))
                                 << BSON("op" << "i"
                                              << "tid" << nss2.tenantId().value() << "ns"
                                              << nss2.toString_forTest() << "ui" << uuid2 << "o"
                                              << BSON("_id" << 2 << "data"
                                                            << "z")
                                              << "o2" << BSON("_id" << 2))
                                 << BSON("op" << "i"
                                              << "tid" << nss2.tenantId().value() << "ns"
                                              << nss2.toString_forTest() << "ui" << uuid2 << "o"
                                              << BSON("_id" << 3 << "data"
                                                            << "w")
                                              << "o2" << BSON("_id" << 3))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), o);

    // This test assumes that the top level tenantId matches the tenantId in the first entry
    ASSERT_EQ(oplogEntry.getTid(), nss1.tenantId());
    ASSERT(!oplogEntry.shouldPrepare());
    ASSERT_FALSE(oplogEntryObj.hasField("prepare"));
}

TEST_P(OpObserverTransactionEndOfTransactionTest, TransactionalUpdateTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "update");

    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);

    const auto criteria1 = BSON("_id" << 0);
    const auto preImageDoc1 = criteria1;
    CollectionUpdateArgs updateArgs1{preImageDoc1};
    updateArgs1.criteria = criteria1;
    updateArgs1.stmtIds = {0};
    updateArgs1.updatedDoc = BSON("_id" << 0 << "data"
                                        << "x");
    updateArgs1.update = BSON("$set" << BSON("data" << "x"));
    OplogUpdateEntryArgs update1(&updateArgs1, *autoColl1);

    const auto criteria2 = BSON("_id" << 1);
    const auto preImageDoc2 = criteria2;
    CollectionUpdateArgs updateArgs2{preImageDoc2};
    updateArgs2.criteria = criteria2;
    updateArgs2.stmtIds = {1};
    updateArgs2.updatedDoc = BSON("_id" << 1 << "data"
                                        << "y");
    updateArgs2.update = BSON("$set" << BSON("data" << "y"));
    OplogUpdateEntryArgs update2(&updateArgs2, *autoColl2);

    opObserver().onUpdate(opCtx(), update1);
    opObserver().onUpdate(opCtx(), update2);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntry = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntry);
    auto o = oplogEntry.getObjectField("o");
    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "u"
                           << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                           << BSON("$set" << BSON("data" << "x")) << "o2" << BSON("_id" << 0))
                 << BSON("op" << "u"
                              << "ns" << nss2.toString_forTest() << "ui" << uuid2 << "o"
                              << BSON("$set" << BSON("data" << "y")) << "o2" << BSON("_id" << 1))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), o);
    ASSERT_FALSE(oplogEntry.hasField("prepare"));
    ASSERT_FALSE(oplogEntry.getBoolField("prepare"));
}

TEST_P(OpObserverTransactionEndOfTransactionTest, TransactionalUpdateTestIncludesTenantId) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "update");

    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);

    const auto criteria1 = BSON("_id" << 0);
    const auto preImageDoc1 = criteria1;
    CollectionUpdateArgs updateArgs1{preImageDoc1};
    updateArgs1.criteria = criteria1;
    updateArgs1.stmtIds = {0};
    updateArgs1.updatedDoc = BSON("_id" << 0 << "data"
                                        << "x");
    updateArgs1.update = BSON("$set" << BSON("data" << "x"));
    OplogUpdateEntryArgs update1(&updateArgs1, *autoColl1);

    const auto criteria2 = BSON("_id" << 1);
    const auto preImageDoc2 = criteria2;
    CollectionUpdateArgs updateArgs2{preImageDoc2};
    updateArgs2.criteria = criteria2;
    updateArgs2.stmtIds = {1};
    updateArgs2.updatedDoc = BSON("_id" << 1 << "data"
                                        << "y");
    updateArgs2.update = BSON("$set" << BSON("data" << "y"));
    OplogUpdateEntryArgs update2(&updateArgs2, *autoColl2);

    opObserver().onUpdate(opCtx(), update1);
    opObserver().onUpdate(opCtx(), update2);

    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    auto o = oplogEntry.getObject();

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "u"
                           << "tid" << nss1.tenantId().value() << "ns" << nss1.toString_forTest()
                           << "ui" << uuid1 << "o" << BSON("$set" << BSON("data" << "x")) << "o2"
                           << BSON("_id" << 0))
                 << BSON("op" << "u"
                              << "tid" << nss2.tenantId().value() << "ns" << nss2.toString_forTest()
                              << "ui" << uuid2 << "o" << BSON("$set" << BSON("data" << "y")) << "o2"
                              << BSON("_id" << 1))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), o);

    // This test assumes that the top level tenantId matches the tenantId in the first entry
    ASSERT_EQ(oplogEntry.getTid(), nss1.tenantId());
    ASSERT_FALSE(oplogEntryObj.hasField("prepare"));
    ASSERT_FALSE(oplogEntryObj.getBoolField("prepare"));
}

TEST_P(OpObserverTransactionEndOfTransactionTest, TransactionalDeleteTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "delete");

    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    OplogDeleteEntryArgs args;

    auto doc1 = BSON("_id" << 0 << "data"
                           << "x");
    const auto& documentKeyX = getDocumentKey(*autoColl1, doc1);
    opObserver().onDelete(opCtx(), *autoColl1, 0, doc1, documentKeyX, args);

    auto doc2 = BSON("_id" << 1 << "data"
                           << "y");
    const auto& documentKeyY = getDocumentKey(*autoColl2, doc2);
    opObserver().onDelete(opCtx(), *autoColl2, 0, doc2, documentKeyY, args);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntry = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntry);
    auto o = oplogEntry.getObjectField("o");
    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "d"
                                                << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                                << "o" << BSON("_id" << 0))
                                      << BSON("op" << "d"
                                                   << "ns" << nss2.toString_forTest() << "ui"
                                                   << uuid2 << "o" << BSON("_id" << 1))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), o);
    ASSERT_FALSE(oplogEntry.hasField("prepare"));
    ASSERT_FALSE(oplogEntry.getBoolField("prepare"));
}

TEST_P(OpObserverTransactionEndOfTransactionTest, TransactionalDeleteTestIncludesTenantId) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "delete");

    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    OplogDeleteEntryArgs args;

    auto doc1 = BSON("_id" << 0 << "data"
                           << "x");
    const auto& documentKeyX = getDocumentKey(*autoColl1, doc1);
    opObserver().onDelete(opCtx(), *autoColl1, 0, doc1, documentKeyX, args);

    auto doc2 = BSON("_id" << 1 << "data"
                           << "y");
    const auto& documentKeyY = getDocumentKey(*autoColl2, doc2);
    opObserver().onDelete(opCtx(), *autoColl2, 0, doc2, documentKeyY, args);

    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(oplogEntryObj);
    OplogEntry oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    auto o = oplogEntry.getObject();

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "d"
                           << "tid" << nss1.tenantId().value() << "ns" << nss1.toString_forTest()
                           << "ui" << uuid1 << "o" << BSON("_id" << 0))
                 << BSON("op" << "d"
                              << "tid" << nss2.tenantId().value() << "ns" << nss2.toString_forTest()
                              << "ui" << uuid2 << "o" << BSON("_id" << 1))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), o);

    // This test assumes that the top level tenantId matches the tenantId in the first entry
    ASSERT_EQ(oplogEntry.getTid(), nss1.tenantId());
    ASSERT_FALSE(oplogEntryObj.hasField("prepare"));
    ASSERT_FALSE(oplogEntryObj.getBoolField("prepare"));
}

INSTANTIATE_TEST_SUITE_P(AllowEndOfTransaction,
                         OpObserverTransactionEndOfTransactionTest,
                         testing::Bool());

/**
 * Test fixture for testing OpObserver behavior specific to retryable findAndModify.
 */
class OpObserverRetryableFindAndModifyTest : public OpObserverTxnParticipantTest {
public:
    void tearDown() override {
        OpObserverTxnParticipantTest::tearDown();
    }

    void setUp() override {
        OpObserverTest::setUp();
        auto opCtx = cc().makeOperationContext();
        reset(opCtx.get(), nss, uuid);
    }

protected:
    void testRetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage() {
        NamespaceString nss = NamespaceString::createNamespaceString_forTest(
            /*tenantId=*/boost::none, "test", "coll");
        const auto criteria = BSON("_id" << 0);
        const auto preImageDoc = criteria;
        CollectionUpdateArgs updateArgs{preImageDoc};
        updateArgs.criteria = criteria;
        updateArgs.stmtIds = {0};
        updateArgs.updatedDoc = BSON("_id" << 0 << "data"
                                           << "x");
        updateArgs.update = BSON("$set" << BSON("data" << "x"));
        updateArgs.storeDocOption = CollectionUpdateArgs::StoreDocOption::PostImage;

        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        OplogUpdateEntryArgs update(&updateArgs, *autoColl);
        update.retryableFindAndModifyLocation = RetryableFindAndModifyLocation::kSideCollection;

        opObserver().onUpdate(opCtx(), update);
        commit();

        // Asserts that only a single oplog entry was created. In essence, we did not create any
        // no-op image entries in the oplog.
        const auto oplogEntry = assertGetSingleOplogEntry();
        ASSERT_FALSE(oplogEntry.hasField(repl::OplogEntryBase::kPreImageOpTimeFieldName));
        ASSERT_FALSE(oplogEntry.hasField(repl::OplogEntryBase::kPostImageOpTimeFieldName));
        ASSERT_TRUE(oplogEntry.hasField(repl::OplogEntryBase::kNeedsRetryImageFieldName));
        ASSERT_EQUALS(oplogEntry.getStringField(repl::OplogEntryBase::kNeedsRetryImageFieldName),
                      "postImage"sv);

        finish();
    }

    void testRetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage() {
        NamespaceString nss =
            NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
        const auto criteria = BSON("_id" << 0);
        const auto preImageDoc = BSON("_id" << 0 << "data"
                                            << "y");
        CollectionUpdateArgs updateArgs{preImageDoc};
        updateArgs.criteria = criteria;
        updateArgs.stmtIds = {0};
        updateArgs.update = BSON("$set" << BSON("data" << "x"));
        updateArgs.storeDocOption = CollectionUpdateArgs::StoreDocOption::PreImage;

        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        OplogUpdateEntryArgs update(&updateArgs, *autoColl);
        update.retryableFindAndModifyLocation = RetryableFindAndModifyLocation::kSideCollection;

        opObserver().onUpdate(opCtx(), update);
        commit();

        // Asserts that only a single oplog entry was created. In essence, we did not create any
        // no-op image entries in the oplog.
        const auto oplogEntry = assertGetSingleOplogEntry();
        ASSERT_FALSE(oplogEntry.hasField(repl::OplogEntryBase::kPreImageOpTimeFieldName));
        ASSERT_FALSE(oplogEntry.hasField(repl::OplogEntryBase::kPostImageOpTimeFieldName));
        ASSERT_TRUE(oplogEntry.hasField(repl::OplogEntryBase::kNeedsRetryImageFieldName));
        ASSERT_EQUALS(oplogEntry.getStringField(repl::OplogEntryBase::kNeedsRetryImageFieldName),
                      "preImage"sv);

        finish();
    }

    void testRetryableFindAndModifyDeleteHasNeedsRetryImage() {


        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        const auto deletedDoc = BSON("_id" << 0 << "data"
                                           << "x");
        const auto& documentKey = getDocumentKey(*autoColl, deletedDoc);
        OplogDeleteEntryArgs args;
        args.retryableFindAndModifyLocation = RetryableFindAndModifyLocation::kSideCollection;
        opObserver().onDelete(opCtx(), *autoColl, 0, deletedDoc, documentKey, args);
        commit();

        // Asserts that only a single oplog entry was created. In essence, we did not create any
        // no-op image entries in the oplog.
        const auto oplogEntry = assertGetSingleOplogEntry();
        ASSERT_FALSE(oplogEntry.hasField(repl::OplogEntryBase::kPreImageOpTimeFieldName));
        ASSERT_FALSE(oplogEntry.hasField(repl::OplogEntryBase::kPostImageOpTimeFieldName));
        ASSERT_TRUE(oplogEntry.hasField(repl::OplogEntryBase::kNeedsRetryImageFieldName));
        ASSERT_EQUALS(oplogEntry.getStringField(repl::OplogEntryBase::kNeedsRetryImageFieldName),
                      "preImage"sv);

        finish();
    }

    NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    UUID uuid = UUID::gen();

    virtual void commit() = 0;

    virtual void finish() {}

    virtual BSONObj assertGetSingleOplogEntry() = 0;
};

class OpObserverRetryableFindAndModifyOutsideTransactionTest
    : public OpObserverRetryableFindAndModifyTest {
public:
    void setUp() override {
        OpObserverRetryableFindAndModifyTest::setUp();
        setUpObserverContext();
        setUpRetryableWrite();
    }

protected:
    void commit() final {};

    BSONObj assertGetSingleOplogEntry() final {
        return getSingleOplogEntry(opCtx());
    }
};

TEST_F(OpObserverRetryableFindAndModifyOutsideTransactionTest,
       RetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage) {
    WriteUnitOfWork wuow{opCtx()};
    testRetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyOutsideTransactionTest,
       RetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage) {
    WriteUnitOfWork wuow{opCtx()};
    testRetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyOutsideTransactionTest,
       RetryableFindAndModifyDeleteHasNeedsRetryImage) {
    WriteUnitOfWork wuow{opCtx()};
    testRetryableFindAndModifyDeleteHasNeedsRetryImage();
}

class OpObserverRetryableFindAndModifyInsideUnpreparedRetryableInternalTransactionTest
    : public OpObserverRetryableFindAndModifyTest {
public:
    void setUp() override {
        OpObserverRetryableFindAndModifyTest::setUp();
        setUpObserverContext();
        setUpRetryableInternalTransaction();
    }

protected:
    void commit() final {
        commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    };

    BSONObj assertGetSingleOplogEntry() final {
        return getInnerEntryFromSingleApplyOpsOplogEntry(opCtx());
    }
};

TEST_F(OpObserverRetryableFindAndModifyInsideUnpreparedRetryableInternalTransactionTest,
       RetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage) {
    WriteUnitOfWork wuow{opCtx()};
    testRetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyInsideUnpreparedRetryableInternalTransactionTest,
       RetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage) {
    WriteUnitOfWork wuow{opCtx()};
    testRetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyInsideUnpreparedRetryableInternalTransactionTest,
       RetryableFindAndModifyDeleteHasNeedsRetryImage) {
    WriteUnitOfWork wuow{opCtx()};
    testRetryableFindAndModifyDeleteHasNeedsRetryImage();
}

class OpObserverRetryableFindAndModifyInsidePreparedRetryableInternalTransactionTest
    : public OpObserverRetryableFindAndModifyTest {
public:
    void setUp() override {
        OpObserverRetryableFindAndModifyTest::setUp();
        setUpObserverContext();
        setUpRetryableInternalTransaction();
    }

protected:
    void commit() final {
        prepareTransaction(txnParticipant().getNumberOfPrePostImagesToWriteForTest());
        TransactionParticipant::get(opCtx()).stashTransactionResources(opCtx());
    };

    void finish() final {
        TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(),
                                                                         "abortTransaction");
    }

    BSONObj assertGetSingleOplogEntry() final {
        return getInnerEntryFromSingleApplyOpsOplogEntry(opCtx());
    }
};

TEST_F(OpObserverRetryableFindAndModifyInsidePreparedRetryableInternalTransactionTest,
       RetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "update");
    testRetryableFindAndModifyUpdateRequestingPostImageHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyInsidePreparedRetryableInternalTransactionTest,
       RetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "update");
    testRetryableFindAndModifyUpdateRequestingPreImageHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyInsidePreparedRetryableInternalTransactionTest,
       RetryableFindAndModifyDeleteHasNeedsRetryImage) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "delete");
    testRetryableFindAndModifyDeleteHasNeedsRetryImage();
}

TEST_F(OpObserverRetryableFindAndModifyInsidePreparedRetryableInternalTransactionTest,
       StartOpTimeIsFirstApplyOpsEntryWhenImageSlotComesFirst) {
    unittest::ServerParameterGuard maxOps("maxNumberOfTransactionOperationsInSingleOplogEntry", 1);
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "update");
    {
        AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
        // A findAndModify that stores its pre-image, so an image slot is reserved before its entry.
        CollectionUpdateArgs updateArgs{BSON("_id" << 0)};
        updateArgs.criteria = BSON("_id" << 0);
        updateArgs.stmtIds = {0};
        updateArgs.update = BSON("$set" << BSON("data" << "x"));
        updateArgs.storeDocOption = CollectionUpdateArgs::StoreDocOption::PreImage;
        OplogUpdateEntryArgs update(&updateArgs, *autoColl);
        update.retryableFindAndModifyLocation = RetryableFindAndModifyLocation::kSideCollection;
        opObserver().onUpdate(opCtx(), update);
        // With one operation per entry, the insert goes in a second applyOps entry.
        std::vector<InsertStatement> inserts{InsertStatement(1, BSON("_id" << 1))};
        opObserver().onInserts(
            opCtx(), *autoColl, inserts.begin(), inserts.end(), {}, {false}, false);
    }
    auto reservedSlots =
        prepareTransaction(txnParticipant().getNumberOfPrePostImagesToWriteForTest());
    TransactionParticipant::get(opCtx()).stashTransactionResources(opCtx());
    // Abort the prepared transaction even if an assertion below fails.
    ON_BLOCK_EXIT([&] { finish(); });

    // Slots: 0 is the image slot, 1 the first applyOps entry, 2 the prepare entry.
    const auto firstEntry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx(), 2)[0]));
    ASSERT_EQ(firstEntry.getOpTime(), reservedSlots[1]);
    // The primary's 'config.transactions' entry starts at the first applyOps entry, not slot 0.
    const auto txnRecord =
        DBDirectClient(opCtx()).findOne(NamespaceString::kSessionTransactionsTableNamespace,
                                        BSON("_id" << session()->getSessionId().toBSON()));
    ASSERT_BSONOBJ_EQ(txnRecord["startOpTime"].Obj(), firstEntry.getOpTime().toBSON());
}

boost::optional<OplogEntry> findByTimestamp(const std::vector<BSONObj>& oplogs, Timestamp ts) {
    for (auto& oplog : oplogs) {
        const auto& entry = assertGet(OplogEntry::parse(oplog));
        if (entry.getTimestamp() == ts) {
            return entry;
        }
    }
    return boost::none;
}

using StoreDocOption = CollectionUpdateArgs::StoreDocOption;

namespace {
const auto kNonFaM = StoreDocOption::None;
const auto kFaMPre = StoreDocOption::PreImage;
const auto kFaMPost = StoreDocOption::PostImage;

const bool kChangeStreamImagesEnabled = true;
const bool kChangeStreamImagesDisabled = false;

const auto kNotRetryable = RetryableFindAndModifyLocation::kNone;
const auto kRecordInSideCollection = RetryableFindAndModifyLocation::kSideCollection;

const std::vector<bool> kInMultiDocumentTransactionCases{false, true};

const auto noGroup = WriteUnitOfWork::OplogEntryGroupType::noGroup;
const auto kGroup = WriteUnitOfWork::OplogEntryGroupType::nonAtomicGroup;

}  // namespace

struct UpdateTestCase {
    StoreDocOption imageType;
    bool changeStreamImagesEnabled;
    RetryableFindAndModifyLocation retryableOptions;
    WriteUnitOfWork::OplogEntryGroupType oplogGroupType;

    int numOutputOplogs;

    bool isFindAndModify() const {
        return imageType != StoreDocOption::None;
    }

    bool isRetryable() const {
        return retryableOptions != kNotRetryable;
    }

    std::string getImageTypeStr() const {
        switch (imageType) {
            case StoreDocOption::None:
                return "None";
            case StoreDocOption::PreImage:
                return "PreImage";
            case StoreDocOption::PostImage:
                return "PostImage";
        }
        MONGO_UNREACHABLE;
    }

    std::string getRetryableFindAndModifyLocationStr() const {
        switch (retryableOptions) {
            case kNotRetryable:
                return "Not retryable";
            case kRecordInSideCollection:
                return "Images in side collection";
        }
        MONGO_UNREACHABLE;
    }
};

class OnUpdateOutputsTest : public OpObserverTest {
protected:
    void logTestCase(const UpdateTestCase& testCase) {
        LOGV2(5739902,
              "UpdateTestCase",
              "ImageType"_attr = testCase.getImageTypeStr(),
              "ChangeStreamPreAndPostImagesEnabled"_attr = testCase.changeStreamImagesEnabled,
              "RetryableFindAndModifyLocation"_attr =
                  testCase.getRetryableFindAndModifyLocationStr(),
              "OplogGrouping"_attr = testCase.oplogGroupType == kGroup,
              "ExpectedOplogEntries"_attr = testCase.numOutputOplogs);
    }

    void initializeOplogUpdateEntryArgs(OperationContext* opCtx,
                                        const UpdateTestCase& testCase,
                                        OplogUpdateEntryArgs* update) {
        update->updateArgs->changeStreamPreAndPostImagesEnabledForCollection =
            testCase.changeStreamImagesEnabled;

        switch (testCase.retryableOptions) {
            case kNotRetryable:
                update->updateArgs->stmtIds = {kUninitializedStmtId};
                break;
            case kRecordInSideCollection:
                update->retryableFindAndModifyLocation =
                    RetryableFindAndModifyLocation::kSideCollection;
                update->updateArgs->stmtIds = {1};
                if (testCase.retryableOptions == kRecordInSideCollection &&
                    testCase.oplogGroupType != kGroup) {
                    // 'getNextOpTimes' requires us to be inside a WUOW when reserving oplog slots.
                    // Skip for grouped (batched) writes -- onBatchedWriteCommit handles its own
                    // oplog slot reservation.
                    WriteUnitOfWork wuow(opCtx);
                    auto reservedSlots = repl::getNextOpTimes(opCtx, 3);
                    update->updateArgs->oplogSlots = reservedSlots;
                    wuow.commit();
                }
                break;
        }
        update->updateArgs->updatedDoc = kPostImageDoc;
        update->updateArgs->update = kUpdate;
        update->updateArgs->storeDocOption = testCase.imageType;
    }

    void checkSideCollectionIfNeeded(
        OperationContext* opCtx,
        const UpdateTestCase& testCase,
        const OplogUpdateEntryArgs& update,
        const std::vector<BSONObj>& oplogs,
        const OplogEntry& updateOplogEntry,
        const boost::optional<OplogEntry>& applyOpsOplogEntry = boost::none) {
        bool checkSideCollection =
            testCase.isFindAndModify() && testCase.retryableOptions == kRecordInSideCollection;
        if (checkSideCollection) {
            repl::ImageEntry imageEntry =
                getImageEntryFromSideCollection(opCtx, *updateOplogEntry.getSessionId());
            const BSONObj& expectedImage = testCase.imageType == StoreDocOption::PreImage
                ? update.updateArgs->preImageDoc
                : update.updateArgs->updatedDoc;
            ASSERT_BSONOBJ_EQ(expectedImage, imageEntry.getImage());
            ASSERT(imageEntry.getImageKind() == updateOplogEntry.getNeedsRetryImage());
            if (applyOpsOplogEntry) {
                ASSERT_FALSE(applyOpsOplogEntry->getNeedsRetryImage());
            }
            if (testCase.imageType == StoreDocOption::PreImage) {
                ASSERT(imageEntry.getImageKind() == repl::RetryImageEnum::kPreImage);
            } else {
                ASSERT(imageEntry.getImageKind() == repl::RetryImageEnum::kPostImage);
            }

            // If 'updateOplogEntry' has opTime T, opTime T-1 must be reserved for potential
            // forged noop oplog entry for the pre/postImage written to the side collection.
            const Timestamp forgeNoopTimestamp = updateOplogEntry.getTimestamp() - 1;
            ASSERT_FALSE(findByTimestamp(oplogs, forgeNoopTimestamp));
        } else {
            ASSERT_FALSE(updateOplogEntry.getNeedsRetryImage());
            if (updateOplogEntry.getSessionId()) {
                ASSERT_FALSE(
                    didWriteImageEntryToSideCollection(opCtx, *updateOplogEntry.getSessionId()));
            } else {
                // Session id is missing only for non-retryable option.
                ASSERT(testCase.retryableOptions == kNotRetryable);
            }
        }
    }

    void checkChangeStreamImagesIfNeeded(OperationContext* opCtx,
                                         const UpdateTestCase& testCase,
                                         const OplogUpdateEntryArgs& update,
                                         const OplogEntry& updateOplogEntry) {
        if (testCase.changeStreamImagesEnabled) {
            BSONObj container;
            ChangeStreamPreImageId preImageId(
                _uuid, updateOplogEntry.getOpTime().getTimestamp(), 0);
            ChangeStreamPreImage preImage = getChangeStreamPreImage(opCtx, preImageId, &container);
            const BSONObj& expectedImage = update.updateArgs->preImageDoc;
            ASSERT_BSONOBJ_EQ(expectedImage, preImage.getPreImage());
            ASSERT_EQ(updateOplogEntry.getWallClockTime(), preImage.getOperationTime());
        }
    }

    void setUp() override {
        OpObserverTest::setUp();
        auto opCtx = cc().makeOperationContext();
        reset(opCtx.get(), _nss, _uuid);
    }

    std::vector<UpdateTestCase> _cases = {
        // Regular updates.
        {kNonFaM, kChangeStreamImagesDisabled, kNotRetryable, noGroup, 1},
        {kNonFaM, kChangeStreamImagesDisabled, kNotRetryable, kGroup, 1},
        {kNonFaM, kChangeStreamImagesEnabled, kNotRetryable, noGroup, 1},
        {kNonFaM, kChangeStreamImagesEnabled, kNotRetryable, kGroup, 1},
        {kNonFaM, kChangeStreamImagesEnabled, kRecordInSideCollection, noGroup, 1},
        {kNonFaM, kChangeStreamImagesEnabled, kRecordInSideCollection, kGroup, 1},
        // FindAndModify asking for a preImage.
        {kFaMPre, kChangeStreamImagesDisabled, kNotRetryable, noGroup, 1},
        {kFaMPre, kChangeStreamImagesDisabled, kNotRetryable, kGroup, 1},
        {kFaMPre, kChangeStreamImagesDisabled, kRecordInSideCollection, noGroup, 1},
        {kFaMPre, kChangeStreamImagesEnabled, kNotRetryable, noGroup, 1},
        {kFaMPre, kChangeStreamImagesEnabled, kNotRetryable, kGroup, 1},
        {kFaMPre, kChangeStreamImagesEnabled, kRecordInSideCollection, noGroup, 1},
        // FindAndModify asking for a postImage.
        {kFaMPost, kChangeStreamImagesDisabled, kNotRetryable, noGroup, 1},
        {kFaMPost, kChangeStreamImagesDisabled, kNotRetryable, kGroup, 1},
        {kFaMPost, kChangeStreamImagesDisabled, kRecordInSideCollection, noGroup, 1},
        {kFaMPost, kChangeStreamImagesEnabled, kNotRetryable, noGroup, 1},
        {kFaMPost, kChangeStreamImagesEnabled, kNotRetryable, kGroup, 1},
        {kFaMPost, kChangeStreamImagesEnabled, kRecordInSideCollection, noGroup, 1}};

    const NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    const UUID _uuid = UUID::gen();

    const BSONObj kCriteria = BSON("_id" << 0);
    const BSONObj kPreImageDoc = BSON("_id" << 0 << "preImage" << true);
    const BSONObj kPostImageDoc = BSON("_id" << 0 << "postImage" << true);
    const BSONObj kUpdate =
        BSON("$set" << BSON("postImage" << true) << "$unset" << BSON("preImage" << 1));
};

TEST_F(OnUpdateOutputsTest, TestNonTransactionFundamentalOnUpdateOutputs) {
    // Register the OpObserverImpl, FindAndModifyImagesOpObserver, and
    // ChangeStreamPreImagesOpObserver to the registry.
    // These OpObservers work together to ensure that images for retryable findAndModify and
    // change streams are written correctly to the respective side collections.
    // It falls into cases where `ReservedTimes` is expected to be instantiated. Due to strong
    // encapsulation, we use the registry that managers the `ReservedTimes` on our behalf.
    auto opObserver = opObserverRegistry();
    opObserver->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver->addObserver(std::make_unique<FindAndModifyImagesOpObserver>());
    opObserver->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    for (std::size_t testIdx = 0; testIdx < _cases.size(); ++testIdx) {
        const auto& testCase = _cases[testIdx];
        logTestCase(testCase);

        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();

        // Phase 1: Clearing any state and setting up fixtures/the update call.
        resetOplogAndTransactions(opCtx);

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        if (testCase.isRetryable()) {
            beginRetryableWriteWithTxnNumber(opCtx, testIdx, contextSession);
        }

        // Phase 2: Call the code we're testing.
        CollectionUpdateArgs updateArgs{kPreImageDoc};
        updateArgs.criteria = kCriteria;

        WriteUnitOfWork wuow(opCtx, testCase.oplogGroupType);
        AutoGetCollection locks(opCtx, _nss, MODE_IX);
        OplogUpdateEntryArgs updateEntryArgs(&updateArgs, *locks);
        initializeOplogUpdateEntryArgs(opCtx, testCase, &updateEntryArgs);
        opObserver->onUpdate(opCtx, updateEntryArgs);
        wuow.commit();

        // Phase 3: Analyze the results:
        // This `getNOplogEntries` also asserts that all oplogs are retrieved.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, testCase.numOutputOplogs);
        // Entries are returned in ascending timestamp order.
        auto updateOplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
        checkSideCollectionIfNeeded(opCtx, testCase, updateEntryArgs, oplogs, updateOplogEntry);
        checkChangeStreamImagesIfNeeded(opCtx, testCase, updateEntryArgs, updateOplogEntry);
    }
}

TEST_F(OnUpdateOutputsTest, TestFundamentalTransactionOnUpdateOutputs) {
    // Register the OpObserverImpl, FindAndModifyImagesOpObserver, and
    // ChangeStreamPreImagesOpObserver to the registry.
    // These OpObservers work together to ensure that images for retryable findAndModify and
    // change streams are written correctly to the respective side collections.
    // It falls into cases where `ReservedTimes` is expected to be instantiated. Due to strong
    // encapsulation, we use the registry that managers the `ReservedTimes` on our behalf.
    auto opObserver = opObserverRegistry();
    opObserver->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver->addObserver(std::make_unique<FindAndModifyImagesOpObserver>());
    opObserver->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    for (std::size_t testIdx = 0; testIdx < _cases.size(); ++testIdx) {
        const auto& testCase = _cases[testIdx];
        if (testCase.oplogGroupType == kGroup) {
            // Transactions cannot use batched writes.
            continue;
        }
        logTestCase(testCase);

        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();

        // Phase 1: Clearing any state and setting up fixtures/the update call.
        resetOplogAndTransactions(opCtx);

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        if (testCase.isRetryable()) {
            beginRetryableInternalTransactionWithTxnNumber(opCtx, testIdx, contextSession);
        } else {
            beginNonRetryableTransactionWithTxnNumber(opCtx, testIdx, contextSession);
        }

        // Phase 2: Call the code we're testing.
        WriteUnitOfWork wuow(opCtx);
        AutoGetCollection locks(opCtx, _nss, MODE_IX);
        CollectionUpdateArgs updateArgs{kPreImageDoc};
        updateArgs.criteria = kCriteria;
        OplogUpdateEntryArgs updateEntryArgs(&updateArgs, *locks);
        initializeOplogUpdateEntryArgs(opCtx, testCase, &updateEntryArgs);

        opObserver->onUpdate(opCtx, updateEntryArgs);
        commitUnpreparedTransaction<OpObserverRegistry>(opCtx, *opObserver);
        wuow.commit();

        // Phase 3: Analyze the results:
        // This `getNOplogEntries` also asserts that all oplogs are retrieved.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, testCase.numOutputOplogs);
        // Entries are returned in ascending timestamp order.
        auto applyOpsOplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
        auto updateOplogEntry = getInnerEntryFromApplyOpsOplogEntry(applyOpsOplogEntry);
        checkSideCollectionIfNeeded(
            opCtx, testCase, updateEntryArgs, oplogs, updateOplogEntry, applyOpsOplogEntry);
        checkChangeStreamImagesIfNeeded(opCtx, testCase, updateEntryArgs, updateOplogEntry);
    }
}

TEST_F(OpObserverTest, ChangeStreamPreImageRecordedForTenantScopedCollection) {
    // A write to a tenant-scoped collection with pre-images enabled records the pre-image in the
    // shared (tenant-less) pre-images collection. The tenant-id is simply ignored if set.
    auto opObserver = opObserverRegistry();
    opObserver->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    resetOplogAndTransactions(opCtx);

    const BSONObj kPreImageDoc = BSON("_id" << 0 << "x" << 0);

    WriteUnitOfWork wuow(opCtx);
    AutoGetCollection locks(opCtx, nss, MODE_IX);
    ASSERT(locks->ns().tenantId());
    CollectionUpdateArgs updateArgs{kPreImageDoc};
    updateArgs.criteria = BSON("_id" << 0);
    updateArgs.update = BSON("$set" << BSON("x" << 1));
    updateArgs.updatedDoc = BSON("_id" << 0 << "x" << 1);
    updateArgs.changeStreamPreAndPostImagesEnabledForCollection = true;
    updateArgs.stmtIds = {kUninitializedStmtId};
    OplogUpdateEntryArgs updateEntryArgs(&updateArgs, *locks);
    opObserver->onUpdate(opCtx, updateEntryArgs);
    wuow.commit();

    auto updateOplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
    BSONObj container;
    ChangeStreamPreImageId preImageId(uuid, updateOplogEntry.getOpTime().getTimestamp(), 0);
    ChangeStreamPreImage preImage = getChangeStreamPreImage(opCtx, preImageId, &container);
    ASSERT_BSONOBJ_EQ(kPreImageDoc, preImage.getPreImage());
}

struct InsertTestCase {
    bool isRetryableWrite;
    int numDocsToInsert;
};
TEST_F(OpObserverTest, TestFundamentalOnInsertsOutputs) {
    // Create a registry that only registers the Impl. It can be challenging to call methods on
    // the Impl directly. It falls into cases where `ReservedTimes` is expected to be instantiated.
    // Due to strong encapsulation, we use the registry that managers the `ReservedTimes` on our
    // behalf.
    OpObserverRegistry opObserver;
    opObserver.addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

    const bool isRetryableWrite = true;
    const bool isNotRetryableWrite = false;
    const int oneDoc = 1;
    const int threeDocs = 3;

    std::vector<InsertTestCase> cases{{isNotRetryableWrite, oneDoc},
                                      {isNotRetryableWrite, threeDocs},
                                      {isRetryableWrite, oneDoc},
                                      {isRetryableWrite, threeDocs}};

    for (std::size_t testIdx = 0; testIdx < cases.size(); ++testIdx) {
        const auto& testCase = cases[testIdx];
        LOGV2(5739904,
              "InsertTestCase",
              "Retryable"_attr = testCase.isRetryableWrite,
              "NumDocsToInsert"_attr = testCase.numDocsToInsert);

        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();
        // Phase 1: Clearing any state and setting up fixtures/the update call.
        resetOplogAndTransactions(opCtx);

        std::vector<InsertStatement> toInsert;
        for (int stmtIdx = 0; stmtIdx < testCase.numDocsToInsert; ++stmtIdx) {
            StmtId stmtId = testCase.isRetryableWrite ? StmtId(stmtIdx) : kUninitializedStmtId;
            toInsert.emplace_back(stmtId, BSON("_id" << stmtIdx));
        }

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        if (testCase.isRetryableWrite) {
            beginRetryableWriteWithTxnNumber(opCtx, testIdx, contextSession);
        }

        // Phase 2: Call the code we're testing.
        AutoGetCollection autoColl(opCtx, nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        opObserver.onInserts(opCtx,
                             *autoColl,
                             toInsert.begin(),
                             toInsert.end(),
                             /*recordIds=*/{},
                             /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
                             /*defaultFromMigrate=*/false);
        wuow.commit();

        // Phase 3: Analyze the results:
        // ----
        // This `getNOplogEntries` also asserts that all oplogs are retrieved.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, toInsert.size());
        // Entries are returned in ascending timestamp order.
        for (std::size_t opIdx = 0; opIdx < oplogs.size(); ++opIdx) {
            const repl::OplogEntry& entry = assertGet(repl::OplogEntry::parse(oplogs[opIdx]));

            ASSERT_BSONOBJ_EQ(entry.getObject(), BSON("_id" << static_cast<int>(opIdx)));
            if (!testCase.isRetryableWrite) {
                ASSERT_FALSE(entry.getSessionId());
                ASSERT_FALSE(entry.getTxnNumber());
                ASSERT(!entry.getIsTimeseries());
                ASSERT_EQ(0, entry.getStatementIds().size());
                continue;
            }

            // Only for retryable writes:
            ASSERT_EQ(opCtx->getLogicalSessionId().value(), entry.getSessionId().value());
            ASSERT_EQ(opCtx->getTxnNumber().value(), entry.getTxnNumber().value());
            ASSERT_EQ(1, entry.getStatementIds().size());
            ASSERT_EQ(StmtId(opIdx), entry.getStatementIds()[0]);
            // When we insert multiple documents in retryable writes, each insert will "link"
            // back to the previous insert. This code verifies that C["prevOpTime"] -> B and
            // B["prevOpTime"] -> A.
            Timestamp expectedPrevWriteOpTime = Timestamp(0, 0);
            if (opIdx > 0) {
                expectedPrevWriteOpTime =
                    oplogs[opIdx - 1][repl::OplogEntryBase::kTimestampFieldName].timestamp();
            }
            ASSERT_EQ(expectedPrevWriteOpTime,
                      entry.getPrevWriteOpTimeInTransaction().value().getTimestamp());
        }

        if (testCase.isRetryableWrite) {
            // Also assert for retryable writes that the `config.transactions` entry's
            // `lastWriteOpTime` and `txnNum` reflects the latest oplog entry.
            SessionTxnRecord transactionRecord = getTxnRecord(opCtx, *opCtx->getLogicalSessionId());
            ASSERT_EQ(oplogs.back()[repl::OplogEntryBase::kTimestampFieldName].timestamp(),
                      transactionRecord.getLastWriteOpTime().getTimestamp());
            ASSERT_EQ(oplogs.back()[repl::OplogEntryBase::kTxnNumberFieldName].Long(),
                      transactionRecord.getTxnNum());
        }
    }
}

struct DeleteTestCase {
    bool changeStreamImagesEnabled;
    RetryableFindAndModifyLocation retryableOptions;
    WriteUnitOfWork::OplogEntryGroupType oplogGroupType;

    int numOutputOplogs;

    bool isRetryable() const {
        return retryableOptions != kNotRetryable;
    }

    std::string getRetryableFindAndModifyLocationStr() const {
        switch (retryableOptions) {
            case kNotRetryable:
                return "Not retryable";
            case kRecordInSideCollection:
                return "Images in side collection";
        }
        MONGO_UNREACHABLE;
    }
};

class BatchedWriteOutputsTest : public OpObserverTest, public testing::WithParamInterface<bool> {
public:
    void setUp() override {
        OpObserverTest::setUp();
        opObserverRegistry()->addObserver(
            std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    }

protected:
    // The maximum numbers of documents that can be deleted in a batch. Assumes _id of integer type.
    // This limit should be chosen such that the total size of delete operations stays under the
    // BSON 16 MB limit.
    // In practice, the number of delete operations is controlled by the server parameters
    // batchedDeletesTargetStagedDocBytes and batchedDeletesTargetBatchDocs, which have much
    // lower defaults.
    // See maxNumberOfBatchedOperationsInSingleOplogEntry and
    // maxSizeOfBatchedOperationsInSingleOplogEntryBytes.
    static const int maxDeleteOpsInBatch = 202000;
    const NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    const NamespaceString _nssWithTid =
        NamespaceString::createNamespaceString_forTest(TenantId(OID::gen()), "test", "coll");

    // Reusable test for asserting batched writes with a single operation are not wrapped in
    // applyOps
    void testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(auto opLoggingFn, bool isRetryable);

    // Performs a batched insert within a WUOW, commits, and returns the resulting applyOps oplog
    // entry.
    repl::OplogEntry commitBatchedInserts(OperationContext* opCtx,
                                          const CollectionPtr& coll,
                                          const std::vector<bool>& fromMigrateFlags);

    // Performs a batched insert of two documents and returns a pair of SingleOpSizeMetadata (first
    // and second document) from the inner applyOps entry.
    std::pair<boost::optional<SingleOpSizeMetadata>, boost::optional<SingleOpSizeMetadata>>
    batchedInsertAndGetSizeMetadata(OperationContext* opCtx,
                                    const NamespaceString& ns,
                                    const BSONObj& doc1,
                                    const BSONObj& doc2,
                                    const std::vector<RecordId>& recordIds) {
        reset(opCtx, ns);
        reset(opCtx, NamespaceString::kRsOplogNamespace);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());
        AutoGetCollection autoColl(opCtx, ns, MODE_IX);
        std::vector<InsertStatement> inserts;
        inserts.emplace_back(doc1);
        inserts.emplace_back(doc2);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts.begin(),
            inserts.end(),
            recordIds,
            /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
        auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
        ASSERT(oplogEntry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps);
        std::vector<repl::OplogEntry> innerEntries;
        repl::ApplyOps::extractOperationsTo(
            oplogEntry, oplogEntry.getEntry().toBSON(), &innerEntries);
        ASSERT_GTE(innerEntries.size(), 1u);
        return {getSizeMetadataFromOplogEntry(innerEntries[0]),
                innerEntries.size() > 1 ? getSizeMetadataFromOplogEntry(innerEntries[1])
                                        : boost::none};
    }

    // Performs a batched update of two documents and returns a pair of SingleOpSizeMetadata (first
    // and second document) from the inner applyOps entry.
    std::pair<boost::optional<SingleOpSizeMetadata>, boost::optional<SingleOpSizeMetadata>>
    batchedUpdateAndGetSizeMetadata(OperationContext* opCtx,
                                    const NamespaceString& ns,
                                    const BSONObj& preImageDoc1,
                                    const BSONObj& updatedDoc1,
                                    const BSONObj& preImageDoc2,
                                    const BSONObj& updatedDoc2,
                                    const RecordId recordId1,
                                    const RecordId recordId2) {
        reset(opCtx, ns);
        reset(opCtx, NamespaceString::kRsOplogNamespace);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());
        AutoGetCollection autoColl(opCtx, ns, MODE_IX);

        CollectionUpdateArgs updateArgs1{preImageDoc1};
        updateArgs1.criteria = preImageDoc1;
        updateArgs1.updatedDoc = updatedDoc1;
        updateArgs1.update = BSON("$set" << updatedDoc1);
        updateArgs1.replicatedRecordId = recordId1;
        OplogUpdateEntryArgs updateEntryArgs1(&updateArgs1, *autoColl);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, updateEntryArgs1);

        CollectionUpdateArgs updateArgs2{preImageDoc2};
        updateArgs2.criteria = preImageDoc2;
        updateArgs2.updatedDoc = updatedDoc2;
        updateArgs2.update = BSON("$set" << updatedDoc2);
        updateArgs2.replicatedRecordId = recordId2;
        OplogUpdateEntryArgs updateEntryArgs2(&updateArgs2, *autoColl);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, updateEntryArgs2);

        wuow.commit();
        auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
        ASSERT(oplogEntry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps);
        std::vector<repl::OplogEntry> innerEntries;
        repl::ApplyOps::extractOperationsTo(
            oplogEntry, oplogEntry.getEntry().toBSON(), &innerEntries);
        ASSERT_GTE(innerEntries.size(), 1u);
        return {getSizeMetadataFromOplogEntry(innerEntries[0]),
                innerEntries.size() > 1 ? getSizeMetadataFromOplogEntry(innerEntries[1])
                                        : boost::none};
    }

    // Performs a batched delete of two documents and returns a pair of SingleOpSizeMetadata (first
    // and second document) from the inner applyOps entry.
    std::pair<boost::optional<SingleOpSizeMetadata>, boost::optional<SingleOpSizeMetadata>>
    batchedDeleteAndGetSizeMetadata(OperationContext* opCtx,
                                    const NamespaceString& ns,
                                    const BSONObj& doc1,
                                    const BSONObj& doc2,
                                    const RecordId& recordId1,
                                    const RecordId& recordId2) {
        reset(opCtx, ns);
        reset(opCtx, NamespaceString::kRsOplogNamespace);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());
        AutoGetCollection autoColl(opCtx, ns, MODE_IX);

        const auto& documentKey1 = getDocumentKey(*autoColl, doc1);
        const auto& documentKey2 = getDocumentKey(*autoColl, doc2);
        OplogDeleteEntryArgs deleteEntryArgs1;
        deleteEntryArgs1.replicatedRecordId = recordId1;
        OplogDeleteEntryArgs deleteEntryArgs2;
        deleteEntryArgs2.replicatedRecordId = recordId2;

        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc1, documentKey1, deleteEntryArgs1);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc2, documentKey2, deleteEntryArgs2);
        wuow.commit();
        auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
        ASSERT(oplogEntry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps);
        std::vector<repl::OplogEntry> innerEntries;
        repl::ApplyOps::extractOperationsTo(
            oplogEntry, oplogEntry.getEntry().toBSON(), &innerEntries);
        ASSERT_GTE(innerEntries.size(), 1u);
        return {getSizeMetadataFromOplogEntry(innerEntries[0]),
                innerEntries.size() > 1 ? getSizeMetadataFromOplogEntry(innerEntries[1])
                                        : boost::none};
    }
};

// Verifies that a WriteUnitOfWork with groupOplogEntries=atomicGroup replicates its writes
// as a single applyOps. Tests WUOWs batching a range of 2 to 5 deletes (inclusive).
TEST_F(BatchedWriteOutputsTest, TestApplyOpsGrouping) {
    const auto nDocsToDelete = 5;
    const BSONObj docsToDelete[nDocsToDelete] = {
        BSON("_id" << 0),
        BSON("_id" << 1),
        BSON("_id" << 2),
        BSON("_id" << 3),
        BSON("_id" << 4),
    };

    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    // Run the test with WUOW's grouping 2 to 5 deletions.
    for (size_t docsToBeBatched = 2; docsToBeBatched <= nDocsToDelete; docsToBeBatched++) {

        // Start a WUOW with groupOplogEntries=atomicGroup. Verify that initialises the
        // BatchedWriteContext.
        auto& bwc = BatchedWriteContext::get(opCtx);
        ASSERT(!bwc.writesAreBatched());
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        ASSERT(bwc.writesAreBatched());

        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

        for (size_t doc = 0; doc < docsToBeBatched; doc++) {
            const auto& documentKey = getDocumentKey(*autoColl, docsToDelete[doc]);
            OplogDeleteEntryArgs args;
            opCtx->getServiceContext()->getOpObserver()->onDelete(
                opCtx, *autoColl, kUninitializedStmtId, docsToDelete[doc], documentKey, args);
        }

        wuow.commit();

        // Retrieve the oplog entries. We expect 'docsToBeBatched' - 1 oplog entries because of
        // previous iteration of this loop that exercised previous batch sizes.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, docsToBeBatched - 1);
        // Entries in ascending timestamp order, so fetch the last one at the back of the
        // vector.
        auto lastOplogEntry = oplogs.back();
        auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

        // The batch consists of an applyOps, whose array contains all deletes issued within the
        // WUOW.
        ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
        std::vector<repl::OplogEntry> innerEntries;
        repl::ApplyOps::extractOperationsTo(
            lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
        ASSERT_EQ(innerEntries.size(), docsToBeBatched);

        for (size_t opIdx = 0; opIdx < docsToBeBatched; opIdx++) {
            const auto innerEntry = innerEntries[opIdx];
            ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
            ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kDelete);
            ASSERT(innerEntry.getNss() == _nss);
            ASSERT(0 == innerEntry.getObject().woCompare(docsToDelete[opIdx]));
        }
    }
}

// getGroupType() converts a top-level noGroup WUOW to atomicGroup when oplog entry grouping is
// enabled. The following tests verify the conversion through the resulting oplog output.

// A retryable write is grouped atomically: the batch replicates as an applyOps tagged
// kApplyOpsAppliedAtomically and stamped with the session id and txnNumber, exactly as an explicit
// retryable atomicGroup batch would (see RetryableAtomicWriteEmitsAppliedAtomicallyTag).
TEST_F(BatchedWriteOutputsTest, RetryableWriteWithPdibGroupsAtomically) {
    // (Generic FCV reference): test requires an initialized FCV to enable the feature flag.
    serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);
    unittest::ServerParameterGuard pdib("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    // Create the collection before resetting the oplog so its 'create' entry isn't counted below.
    reset(opCtx, _nss);
    resetOplogAndTransactions(opCtx);

    std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
    beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);

    // Two ops so the batch produces an applyOps rather than the single-op fast path.
    std::vector<InsertStatement> toInsert;
    toInsert.emplace_back(StmtId(0), BSON("_id" << 0));
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 1));

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        // Default grouping (noGroup); getGroupType performs the conversion.
        WriteUnitOfWork wuow(opCtx);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx, 1).back()));
    EXPECT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
    EXPECT_EQ(entry.getMultiOpType(), repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);
    EXPECT_EQ(opCtx->getLogicalSessionId(), entry.getSessionId());
    EXPECT_EQ(opCtx->getTxnNumber(), entry.getTxnNumber());
}

// A non-retryable write is grouped as a one-shot transaction: it batches into an applyOps that is
// not tagged applied-atomically and carries no txnNumber.
TEST_F(BatchedWriteOutputsTest, NonRetryableWriteWithPdibGroupsAsTransaction) {
    // (Generic FCV reference): test requires an initialized FCV to enable the feature flag.
    serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);
    unittest::ServerParameterGuard pdib("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    std::vector<InsertStatement> toInsert;
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 0));
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 1));

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx, 1).back()));
    EXPECT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
    EXPECT_NE(entry.getMultiOpType(), repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);
    EXPECT_FALSE(entry.getTxnNumber());
}

// Without primary-driven index builds, noGroup is left as-is: writes are not batched, so each
// insert replicates as its own (non-applyOps) oplog entry.
TEST_F(BatchedWriteOutputsTest, WriteWithoutPdibIsNotGrouped) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    std::vector<InsertStatement> toInsert;
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 0));
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 1));

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    // Two individual insert entries, neither wrapped in an applyOps.
    for (const auto& obj : getNOplogEntries(opCtx, 2)) {
        auto entry = assertGet(OplogEntry::parse(obj));
        EXPECT_EQ(entry.getOpType(), repl::OpTypeEnum::kInsert);
        EXPECT_NE(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
    }
}

// Verifies that a WriteUnitOfWork with groupOplogEntries=atomicGroup consisting of an
// insert, an update and a delete replicates as a single applyOps.
TEST_F(BatchedWriteOutputsTest, TestApplyOpsInsertDeleteUpdate) {
    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    // Start a WUOW with groupOplogEntries=atomicGroup. Verify that initialises the
    // BatchedWriteContext.
    auto& bwc = BatchedWriteContext::get(opCtx);
    ASSERT(!bwc.writesAreBatched());
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    ASSERT(bwc.writesAreBatched());

    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    // (0) Insert
    {
        std::vector<InsertStatement> insert;
        insert.emplace_back(BSON("_id" << 0 << "data"
                                       << "x"));
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            insert.begin(),
            insert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(insert.size(), false),
            /*defaultFromMigrate=*/false);
    }
    // (1) Delete
    {
        OplogDeleteEntryArgs args;
        auto doc = BSON("_id" << 1);
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
    }
    // (2) Update
    {
        const auto criteria = BSON("_id" << 2);
        const auto preImageDoc = criteria;
        CollectionUpdateArgs collUpdateArgs{preImageDoc};
        collUpdateArgs.criteria = criteria;
        collUpdateArgs.update = BSON("fieldToUpdate" << "valueToUpdate");
        auto args = OplogUpdateEntryArgs(&collUpdateArgs, *autoColl);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, args);
    }

    // And commit the WUOW
    wuow.commit();

    // Retrieve the oplog entries. Implicitly asserts that there's one and only one oplog entry.
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    // The batch consists of an applyOps, whose array contains the three writes issued within
    // the WUOW.
    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 3);

    {
        const auto innerEntry = innerEntries[0];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT(0 ==
               innerEntry.getObject().woCompare(BSON("_id" << 0 << "data"
                                                           << "x")));
        ASSERT(!innerEntry.getIsTimeseries());
    }
    {
        const auto innerEntry = innerEntries[1];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kDelete);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT(0 == innerEntry.getObject().woCompare(BSON("_id" << 1)));
        ASSERT(!innerEntry.getIsTimeseries());
    }
    {
        const auto innerEntry = innerEntries[2];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kUpdate);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT(0 == innerEntry.getObject().woCompare(BSON("fieldToUpdate" << "valueToUpdate")));
        ASSERT(!innerEntry.getIsTimeseries());
    }
}

TEST_F(BatchedWriteOutputsTest, TestApplyOpsInsertDeleteUpdateOnViewlessTimeseries) {
    unittest::ServerParameterGuard viewlessController(
        "featureFlagCreateViewlessTimeseriesCollections", true);
    unittest::ServerParameterGuard viewlessController2("featureFlagMarkTimeseriesEventsInOplog",
                                                       true);
    NamespaceString curNss = NamespaceString::createNamespaceString_forTest("test.tsColl");

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    auto tsOptions = TimeseriesOptions("t");
    CreateCommand cmd = CreateCommand(curNss);
    cmd.getCreateCollectionRequest().setTimeseries(std::move(tsOptions));
    uassertStatusOK(createCollection(opCtx, cmd));
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    AutoGetCollection autoColl(opCtx, curNss, MODE_IX);
    auto& bwc = BatchedWriteContext::get(opCtx);
    ASSERT(!bwc.writesAreBatched());
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    ASSERT(bwc.writesAreBatched());

    auto doc = BSON("_id" << 0 << "data"
                          << "original"
                          << "timestamp" << Date_t::now());
    auto doc2 = BSON("_id" << 1 << "data"
                           << "original"
                           << "timestamp" << Date_t::now());

    // (0) Insert
    {
        std::vector<InsertStatement> insert;
        insert.emplace_back(doc);
        insert.emplace_back(doc2);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            insert.begin(),
            insert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(insert.size(), false),
            /*defaultFromMigrate=*/false);
    }
    // (1) Delete
    {
        OplogDeleteEntryArgs args;
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
    }
    // (2) Update
    {
        const auto criteria = BSON("_id" << 0 << "data"
                                         << "original"
                                         << "timestamp" << Date_t::now());
        const auto preImageDoc = doc;
        CollectionUpdateArgs collUpdateArgs{preImageDoc};
        collUpdateArgs.criteria = criteria;
        collUpdateArgs.update = BSON("fieldToUpdate" << "valueToUpdate");
        auto args = OplogUpdateEntryArgs(&collUpdateArgs, *autoColl);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, args);
    }
    wuow.commit();

    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 4);

    std::vector<repl::OpTypeEnum> expectedOpTypes = {repl::OpTypeEnum::kInsert,
                                                     repl::OpTypeEnum::kInsert,
                                                     repl::OpTypeEnum::kDelete,
                                                     repl::OpTypeEnum::kUpdate};

    for (size_t i = 0; i < innerEntries.size(); ++i) {
        const auto& innerEntry = innerEntries[i];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == expectedOpTypes[i]);
        ASSERT(innerEntry.getIsTimeseries() == true);
    }
}

// Repeat the same test as above, but assert tenantId is included when available
TEST_F(BatchedWriteOutputsTest, TestApplyOpsInsertDeleteUpdateIncludesTenantId) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);
    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nssWithTid);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    // Start a WUOW with groupOplogEntries=atomicGroup. Verify that initialises the
    // BatchedWriteContext.
    auto& bwc = BatchedWriteContext::get(opCtx);
    ASSERT(!bwc.writesAreBatched());
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    ASSERT(bwc.writesAreBatched());

    AutoGetCollection autoColl(opCtx, _nssWithTid, MODE_IX);

    // (0) Insert
    {
        std::vector<InsertStatement> insert;
        insert.emplace_back(BSON("_id" << 0 << "data"
                                       << "x"));
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            insert.begin(),
            insert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(insert.size(), false),
            /*defaultFromMigrate=*/false);
    }
    // (1) Delete
    {
        OplogDeleteEntryArgs args;
        auto doc = BSON("_id" << 1);
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
    }
    // (2) Update
    {
        const auto criteria = BSON("_id" << 2);
        const auto preImageDoc = criteria;
        CollectionUpdateArgs collUpdateArgs{preImageDoc};
        collUpdateArgs.criteria = criteria;
        collUpdateArgs.update = BSON("fieldToUpdate" << "valueToUpdate");
        auto args = OplogUpdateEntryArgs(&collUpdateArgs, *autoColl);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, args);
    }

    // And commit the WUOW
    wuow.commit();

    // Retrieve the oplog entries. Implicitly asserts that there's one and only one oplog entry.
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    // The batch consists of an applyOps, whose array contains the three writes issued within
    // the WUOW.
    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 3);

    {
        const auto innerEntry = innerEntries[0];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);

        ASSERT_EQ(innerEntry.getNss(), _nssWithTid);

        ASSERT(innerEntry.getTid().has_value());
        ASSERT(*innerEntry.getTid() == *_nssWithTid.tenantId());
        ASSERT(0 ==
               innerEntry.getObject().woCompare(BSON("_id" << 0 << "data"
                                                           << "x")));
    }

    {
        const auto innerEntry = innerEntries[1];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kDelete);

        ASSERT_EQ(innerEntry.getNss(), _nssWithTid);

        ASSERT(innerEntry.getTid().has_value());
        ASSERT(*innerEntry.getTid() == *_nssWithTid.tenantId());
        ASSERT(0 == innerEntry.getObject().woCompare(BSON("_id" << 1)));
    }

    {
        const auto innerEntry = innerEntries[2];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kUpdate);

        ASSERT_EQ(innerEntry.getNss(), _nssWithTid);

        ASSERT(innerEntry.getTid().has_value());
        ASSERT(*innerEntry.getTid() == *_nssWithTid.tenantId());
        ASSERT(0 == innerEntry.getObject().woCompare(BSON("fieldToUpdate" << "valueToUpdate")));
    }
}

// Verifies an empty WUOW doesn't generate an oplog entry.
TEST_F(BatchedWriteOutputsTest, testEmptyWUOW) {
    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    // Start and commit an empty WUOW.
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    wuow.commit();

    // The getNOplogEntries call below asserts that the oplog is empty.
    getNOplogEntries(opCtx, 0);
}

// Verifies a large WUOW that is within 16MB of oplog entry succeeds.
TEST_F(BatchedWriteOutputsTest, testWUOWLarge) {
    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);

    // Delete BatchedWriteOutputsTest::maxDeleteOpsInBatch documents in a single batch, which is the
    // maximum number of docs that can be batched while staying within 16MB of applyOps.
    for (int docId = 0; docId < BatchedWriteOutputsTest::maxDeleteOpsInBatch; docId++) {
        OplogDeleteEntryArgs args;
        auto doc = BSON("_id" << docId);
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
    }
    wuow.commit();

    // Retrieve the oplog entries, implicitly asserting that there's exactly one entry in the
    // whole oplog.
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    // The batch consists of an applyOps, whose array contains all deletes issued within the
    // WUOW.
    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT(innerEntries.size() == BatchedWriteOutputsTest::maxDeleteOpsInBatch);
    for (int opIdx = 0; opIdx < BatchedWriteOutputsTest::maxDeleteOpsInBatch; opIdx++) {
        BSONObj o = BSON("_id" << opIdx);
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kDelete);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT(0 == innerEntry.getObject().woCompare(o));
    }
}

// Verifies a retryable atomicGroup batch emits an applyOps tagged
// kApplyOpsAppliedAtomically with the session metadata, and updates config.transactions.
TEST_F(BatchedWriteOutputsTest, RetryableAtomicWriteEmitsAppliedAtomicallyTag) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    // Create the collection before resetting the oplog so its 'create' entry isn't counted below.
    reset(opCtx, _nss);
    resetOplogAndTransactions(opCtx);

    std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
    beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);

    // Two ops so the batch produces an applyOps rather than the single-op fast path; one carries a
    // statement id, one doesn't (a kUninitializedStmtId insert yields an op with no statement ids).
    std::vector<InsertStatement> toInsert;
    toInsert.emplace_back(StmtId(0), BSON("_id" << 0));
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 1));

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
    auto entry = assertGet(OplogEntry::parse(oplogs.back()));

    // The batch replicates as a single applyOps tagged kApplyOpsAppliedAtomically.
    EXPECT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
    EXPECT_EQ(entry.getMultiOpType(), repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);

    // Session info is stamped on the applyOps entry; statement ids live on the inner ops, not the
    // top level. Compare the optionals directly so an absent field fails cleanly rather than
    // throwing from value().
    EXPECT_EQ(opCtx->getLogicalSessionId(), entry.getSessionId());
    EXPECT_EQ(opCtx->getTxnNumber(), entry.getTxnNumber());
    // Present but null: the only chain entry links to the (empty) session history.
    EXPECT_EQ(entry.getPrevWriteOpTimeInTransaction(), repl::OpTime());
    EXPECT_EQ(0, entry.getStatementIds().size());

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(2u, innerEntries.size());
    ASSERT_EQ(1, innerEntries[0].getStatementIds().size());
    EXPECT_EQ(StmtId(0), innerEntries[0].getStatementIds()[0]);
    EXPECT_EQ(0, innerEntries[1].getStatementIds().size());

    // config.transactions is updated to point at this (terminal) applyOps entry.
    auto txnRecord = getTxnRecord(opCtx, *opCtx->getLogicalSessionId());
    EXPECT_EQ(oplogs.back()[repl::OplogEntryBase::kTimestampFieldName].timestamp(),
              txnRecord.getLastWriteOpTime().getTimestamp());
    EXPECT_EQ(opCtx->getTxnNumber(), txnRecord.getTxnNum());
}

// Verifies an oversized retryable atomicGroup batch replicates as a chain of applyOps
// entries: every entry is tagged kApplyOpsAppliedAtomically and linked via prevOpTime, and
// config.transactions is updated only once, pointing at the terminal entry. The per-applyOps
// op-count limit is lowered so a small batch splits into multiple entries.
TEST_F(BatchedWriteOutputsTest, RetryableAtomicWriteChainTagsAndLinksEveryEntry) {
    unittest::ServerParameterGuard largeBatch("featureFlagLargeBatchedOperations", true);
    unittest::ServerParameterGuard countLimit("maxNumberOfBatchedOperationsInSingleOplogEntry", 1);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    // Create the collection before resetting the oplog so its 'create' entry isn't counted below.
    reset(opCtx, _nss);
    resetOplogAndTransactions(opCtx);

    std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
    beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);

    // One retryable insert plus stmtId-less inserts; with the count limit at 1, each op lands in
    // its own applyOps entry, forming a chain.
    const int kNumOps = 3;
    std::vector<InsertStatement> toInsert;
    toInsert.emplace_back(StmtId(0), BSON("_id" << 0));
    for (int i = 1; i < kNumOps; i++) {
        toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << i));
    }

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, kNumOps);
    repl::OpTime
        prevOpTime;  // first chain entry links to the (empty) session history: a null optime
    for (int i = 0; i < kNumOps; i++) {
        auto entry = assertGet(OplogEntry::parse(oplogs[i]));
        EXPECT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
        EXPECT_EQ(entry.getMultiOpType(), repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);
        EXPECT_EQ(opCtx->getLogicalSessionId(), entry.getSessionId());
        EXPECT_EQ(opCtx->getTxnNumber(), entry.getTxnNumber());
        EXPECT_EQ(entry.getPrevWriteOpTimeInTransaction(), prevOpTime);
        prevOpTime = entry.getOpTime();
    }

    // config.transactions points at the terminal (last) entry only.
    auto txnRecord = getTxnRecord(opCtx, *opCtx->getLogicalSessionId());
    EXPECT_EQ(oplogs.back()[repl::OplogEntryBase::kTimestampFieldName].timestamp(),
              txnRecord.getLastWriteOpTime().getTimestamp());
}

// Each statement of one retryable write stamps a link to the previous statement's terminal entry,
// chaining them into a single session history. The second statement is oversized, so the link is
// written on the first entry of a chain rather than on a lone entry.
TEST_F(BatchedWriteOutputsTest, RetryableAtomicWriteChainLinksAcrossStatements) {
    unittest::ServerParameterGuard largeBatch("featureFlagLargeBatchedOperations", true);
    unittest::ServerParameterGuard countLimit("maxNumberOfBatchedOperationsInSingleOplogEntry", 2);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    resetOplogAndTransactions(opCtx);

    std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
    beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);

    // One statement's inserts in a WUOW; only the first carries a statement id, as a real
    // retryable statement's internal ops would.
    auto runStatement = [&](StmtId stmtId, int firstDocId, int numOps) {
        std::vector<InsertStatement> toInsert;
        toInsert.emplace_back(stmtId, BSON("_id" << firstDocId));
        for (int i = 1; i < numOps; i++) {
            toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << (firstDocId + i)));
        }
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    };

    // Statement 0 fits in one applyOps entry; statement 1 needs two.
    runStatement(StmtId(0), /*firstDocId=*/0, /*numOps=*/2);
    runStatement(StmtId(1), /*firstDocId=*/10, /*numOps=*/4);

    auto oplogs = getNOplogEntries(opCtx, 3);
    auto stmt0 = assertGet(OplogEntry::parse(oplogs[0]));
    auto stmt1First = assertGet(OplogEntry::parse(oplogs[1]));
    auto stmt1Terminal = assertGet(OplogEntry::parse(oplogs[2]));

    for (const auto& entry : {stmt0, stmt1First, stmt1Terminal}) {
        EXPECT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
        EXPECT_EQ(entry.getMultiOpType(), repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);
        EXPECT_EQ(opCtx->getLogicalSessionId(), entry.getSessionId());
        EXPECT_EQ(opCtx->getTxnNumber(), entry.getTxnNumber());
    }

    // The session's first write links to nothing, but the field must be present-and-null, not
    // omitted: TransactionHistoryIterator rejects an entry with no prevOpTime field.
    EXPECT_TRUE(oplogs[0].hasField(repl::OplogEntry::kPrevWriteOpTimeInTransactionFieldName));
    ASSERT_TRUE(stmt0.getPrevWriteOpTimeInTransaction());
    EXPECT_TRUE(stmt0.getPrevWriteOpTimeInTransaction()->isNull());

    // Statement 1's first entry links back to statement 0's terminal rather than being severed;
    // this is the cross-statement link the op observer must stamp.
    EXPECT_EQ(stmt1First.getPrevWriteOpTimeInTransaction(), stmt0.getOpTime());

    // Within statement 1 the link is the ordinary intra-batch one.
    EXPECT_EQ(stmt1Terminal.getPrevWriteOpTimeInTransaction(), stmt1First.getOpTime());

    // Only statement 1's terminal entry is recorded as the session's last write.
    auto txnRecord = getTxnRecord(opCtx, *opCtx->getLogicalSessionId());
    EXPECT_EQ(stmt1Terminal.getOpTime(), txnRecord.getLastWriteOpTime());
}

// Verifies a WUOW that would result in a an oplog entry >16MB fails with TransactionTooLarge.
TEST_F(BatchedWriteOutputsTest, testWUOWTooLarge) {
    unittest::ServerParameterGuard featureFlagController("featureFlagLargeBatchedOperations",
                                                         false);

    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);

    // Attempt to delete more documents than allowed in a single applyOps batch because the
    // generated entry exceeds the limit of 16MB for an applyOps entry.
    int approximateDifferenceBetweenBSONObjMaxUserAndInternalSize = 2000;
    for (int docId = 0; docId < BatchedWriteOutputsTest::maxDeleteOpsInBatch +
             approximateDifferenceBetweenBSONObjMaxUserAndInternalSize + 1;
         docId++) {
        OplogDeleteEntryArgs args;
        auto doc = BSON("_id" << docId);
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
    }

    // This test used to rely on the BSONObjBuilder in packTransactionStatementsForApplyOps()
    // to throw a TransactionTooLarge exception when it is unable to build a BSONObj with the
    // delete operations. Now, we check the limit earlier in OpObserver::onBatchedWriteCommit()
    // using the results from TransactionOperations::getApplyOpsInfo().
    ASSERT_THROWS_CODE(wuow.commit(), DBException, ErrorCodes::TransactionTooLarge);

    // The getNOplogEntries call below asserts that the oplog is empty.
    getNOplogEntries(opCtx, 0);
}

// TODO SERVER-66577: Remove.
TEST_F(BatchedWriteOutputsTest, RuntimeOpCountLimitThrowsWithFeatureFlagOff) {
    unittest::ServerParameterGuard featureFlagScope("featureFlagLargeBatchedOperations", false);

    constexpr int kDocsInBatch = 5;
    constexpr int kOpLimitForTransactionTooLarge = 1;
    ASSERT_LT(kOpLimitForTransactionTooLarge, kDocsInBatch);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();

    // Batching is not restricted by default.
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    {
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        for (int docId = 0; docId < kDocsInBatch; docId++) {
            OplogDeleteEntryArgs args;
            auto doc = BSON("_id" << docId);
            const auto& documentKey = getDocumentKey(*autoColl, doc);
            opCtx->getServiceContext()->getOpObserver()->onDelete(
                opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
        }
        wuow.commit();
    }
    getNOplogEntries(opCtx, 1);

    // With the feature flag off, exceeding maxNumberOfBatchedOperationsInSingleOplogEntry will
    // throw.
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    unittest::ServerParameterGuard opCountLimit("maxNumberOfBatchedOperationsInSingleOplogEntry",
                                                kOpLimitForTransactionTooLarge);
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
    for (int docId = 0; docId < kDocsInBatch; docId++) {
        OplogDeleteEntryArgs args;
        auto doc = BSON("_id" << docId);
        const auto& documentKey = getDocumentKey(*autoColl, doc);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
    }
    ASSERT_THROWS_CODE(wuow.commit(), DBException, ErrorCodes::TransactionTooLarge);
    getNOplogEntries(opCtx, 0);
}

TEST_F(BatchedWriteOutputsTest, RuntimeLimitsAffectApplyOpsBatchingWithFeatureFlagOn) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();

    constexpr int kDocsInBatch = 2;
    constexpr int kSmallSizeLimitBytes = 200;
    constexpr int kLargeSizeLimitBytes = 16 * 1024 * 1024;
    constexpr int kSmallOpLimit = 1;
    constexpr int kLargeOpLimit = 10;

    const auto makeDoc = [](int id) {
        return BSON("_id" << id << "padding" << std::string(170, 'x'));
    };

    auto verifyOplogEntryCount = [&](int maxOps, int maxBytes, size_t expectedEntries) {
        reset(opCtx, _nss);
        reset(opCtx, NamespaceString::kRsOplogNamespace);
        unittest::ServerParameterGuard maxOpsController(
            "maxNumberOfBatchedOperationsInSingleOplogEntry", maxOps);
        unittest::ServerParameterGuard maxBytesController(
            "maxSizeOfBatchedOperationsInSingleOplogEntryBytes", maxBytes);

        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        for (int docId = 0; docId < kDocsInBatch; ++docId) {
            OplogDeleteEntryArgs args;
            auto doc = makeDoc(docId);
            const auto& documentKey = getDocumentKey(*autoColl, doc);
            opCtx->getServiceContext()->getOpObserver()->onDelete(
                opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
        }
        wuow.commit();

        auto oplogs = getNOplogEntries(opCtx, expectedEntries);
        for (const auto& oplog : oplogs) {
            auto parsed = assertGet(repl::OplogEntry::parse(oplog));
            ASSERT_EQ(repl::OpTypeEnum::kCommand, parsed.getOpType());
            ASSERT_EQ(repl::OplogEntry::CommandType::kApplyOps, parsed.getCommandType());
        }
    };

    // No splitting with large limits.
    verifyOplogEntryCount(/*maxOps=*/kLargeOpLimit,
                          /*maxBytes=*/kLargeSizeLimitBytes,
                          /*expectedEntries=*/1);

    // A small op count or oplog entry size limit will cause the operation to be split.
    verifyOplogEntryCount(/*maxOps=*/kLargeOpLimit,
                          /*maxBytes=*/kSmallSizeLimitBytes,
                          /*expectedEntries=*/2);

    verifyOplogEntryCount(/*maxOps=*/kSmallOpLimit,
                          /*maxBytes=*/kLargeSizeLimitBytes,
                          /*expectedEntries=*/2);
}

// Verifies that a WriteUnitOfWork with groupOplogEntries=nonAtomicGroup
// replicates its writes as a single applyOps. Tests WUOWs batching a range of 2 to 5 inserts
// (inclusive).
TEST_F(BatchedWriteOutputsTest, TestVectoredInsertApplyOpsGrouping) {
    const BSONObj docsToInsert[] = {
        BSON("_id" << 0 << "a" << 10),
        BSON("_id" << 1 << "a" << 11),
        BSON("_id" << 2 << "a" << 12),
        BSON("_id" << 3 << "a" << 13),
        BSON("_id" << 4 << "a" << 14),
    };
    constexpr size_t nDocsToInsert = sizeof(docsToInsert) / sizeof(docsToInsert[0]);

    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    // Run the test with WUOW's grouping 2 to 5 inserts.
    for (size_t docsToBeBatched = 2; docsToBeBatched <= nDocsToInsert; docsToBeBatched++) {
        // Start a WUOW with groupOplogEntries=nonAtomicGroup.
        // Verify that initialises the BatchedWriteContext.
        auto& bwc = BatchedWriteContext::get(opCtx);
        ASSERT(!bwc.writesAreBatched());
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::nonAtomicGroup);
        ASSERT(bwc.writesAreBatched());

        std::vector<InsertStatement> inserts;

        for (size_t i = 0; i < docsToBeBatched; i++) {
            inserts.emplace_back(docsToInsert[i]);
        }

        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts.begin(),
            inserts.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();

        // Retrieve the oplog entries. We expect 'docsToBeBatched' - 1 oplog entries because of
        // previous iterations of this loop that exercised previous batch sizes.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, docsToBeBatched - 1);
        // Entries in ascending timestamp order, so fetch the last one at the back of the
        // vector.
        auto lastOplogEntry = oplogs.back();
        auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

        // The batch consists of an applyOps, whose array contains all inserts issued within the
        // WUOW.
        ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
        // The prevOpTime field should be absent for this applyOps.
        ASSERT(!lastOplogEntryParsed.getPrevWriteOpTimeInTransaction());
        // The multiOpType field should be absent for this applyOps.
        ASSERT(!lastOplogEntryParsed.getMultiOpType());
        // Partial transaction field should not be present
        ASSERT_FALSE(lastOplogEntryParsed.isPartialTransaction());
        // This is not in a retryable session, so we should not have statement IDs.
        ASSERT(lastOplogEntryParsed.getStatementIds().empty());

        // Operations should contain the inserts we did.
        std::vector<repl::OplogEntry> innerEntries;
        repl::ApplyOps::extractOperationsTo(
            lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
        ASSERT_EQ(innerEntries.size(), docsToBeBatched);
        for (size_t opIdx = 0; opIdx < docsToBeBatched; opIdx++) {
            const auto innerEntry = innerEntries[opIdx];
            ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
            ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
            ASSERT(innerEntry.getNss() == _nss);
            ASSERT(0 == innerEntry.getObject().woCompare(docsToInsert[opIdx]));
        }
    }
}

TEST_F(BatchedWriteOutputsTest, TestRetryableVectoredInsertApplyOpsGrouping) {
    const BSONObj docsToInsert0[] = {
        BSON("_id" << 0 << "a" << 10),
        BSON("_id" << 1 << "a" << 11),
        BSON("_id" << 2 << "a" << 12),
    };
    constexpr size_t nDocsToInsert0 = sizeof(docsToInsert0) / sizeof(docsToInsert0[0]);

    const BSONObj docsToInsert1[] = {
        BSON("_id" << 3 << "a" << 13),
        BSON("_id" << 4 << "a" << 14),
    };
    constexpr size_t nDocsToInsert1 = sizeof(docsToInsert1) / sizeof(docsToInsert1[0]);

    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    {
        std::unique_ptr<MongoDSessionCatalog::Session> session;
        beginRetryableWriteWithTxnNumber(opCtx, TxnNumber(1), session);
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow0(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts0;

        for (size_t i = 0; i < nDocsToInsert0; i++) {
            inserts0.emplace_back(i, docsToInsert0[i]);
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts0.begin(),
            inserts0.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts0.size(), false),
            /*defaultFromMigrate=*/false);
        wuow0.commit();

        WriteUnitOfWork wuow1(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts1;

        for (size_t i = 0; i < nDocsToInsert1; i++) {
            inserts1.emplace_back(i + nDocsToInsert0, docsToInsert1[i]);
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts1.begin(),
            inserts1.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
            /*defaultFromMigrate=*/false);
        wuow1.commit();
    }

    // Retrieve the oplog entries.  We did two batched WriteUnitsOfWork, so we expect 2.
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 2);
    auto firstOplogEntry = oplogs.front();
    auto firstOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.front()));
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    // Each batch consists of an applyOps, whose array contains all inserts issued within the
    // WUOW.
    ASSERT(firstOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    // The prevOpTime field should be present but null for the first applyOps.
    ASSERT_EQ(firstOplogEntryParsed.getPrevWriteOpTimeInTransaction(), repl::OpTime());
    // The prevOpTime field should be present for the second applyOps, and point to the first
    // one.
    ASSERT_EQ(lastOplogEntryParsed.getPrevWriteOpTimeInTransaction(),
              firstOplogEntryParsed.getOpTime());
    // The multiOpType field should be present for the first applyOps.
    ASSERT_EQ(firstOplogEntryParsed.getMultiOpType(),
              repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);
    // The multiOpType field should be present for the second applyOps.
    ASSERT_EQ(lastOplogEntryParsed.getMultiOpType(),
              repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);
    // Partial transaction fields should not be present
    ASSERT_FALSE(firstOplogEntryParsed.isPartialTransaction());
    ASSERT_FALSE(lastOplogEntryParsed.isPartialTransaction());

    // There should be no statement IDs on the applyOps, only the operations.
    ASSERT(firstOplogEntryParsed.getStatementIds().empty());
    ASSERT(lastOplogEntryParsed.getStatementIds().empty());

    // Operations should contain the inserts we did.
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        firstOplogEntryParsed, firstOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), nDocsToInsert0);
    for (size_t opIdx = 0; opIdx < nDocsToInsert0; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT_EQ(innerEntry.getStatementIds(), std::vector{StmtId(opIdx)});
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert0[opIdx]);
    }
    innerEntries.clear();
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), nDocsToInsert1);
    for (size_t opIdx = 0; opIdx < nDocsToInsert1; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT_EQ(innerEntry.getStatementIds(), std::vector{StmtId(nDocsToInsert0 + opIdx)});
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert1[opIdx]);
    }
}

TEST_F(BatchedWriteOutputsTest, RetryableAtomicWriteWithMultipleStatementBearingOpsTrips) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    std::unique_ptr<MongoDSessionCatalog::Session> session;
    beginRetryableWriteWithTxnNumber(opCtx, TxnNumber(1), session);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    // Two separate inserts in one WUOW, each its own statement-bearing operation.
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    std::vector<InsertStatement> inserts;
    inserts.emplace_back(StmtId(0), BSON("_id" << 0));
    inserts.emplace_back(StmtId(1), BSON("_id" << 1));
    opCtx->getServiceContext()->getOpObserver()->onInserts(
        opCtx,
        *autoColl,
        inserts.begin(),
        inserts.end(),
        /*recordIds=*/{},
        /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
        /*defaultFromMigrate=*/false);

    // Committing trips the assertion that an atomic batch carries at most one statement-bearing
    // operation. tassert both throws and arms the tripwire; clear it so the test doesn't abort at
    // shutdown.
    ASSERT_THROWS_WITH_CHECK(wuow.commit(), DBException, [](const DBException& ex) {
        EXPECT_EQ(ex.code(), 12782600);
        assertionCount.tripwire.subtractAndFetch(1);
    });
}

// An atomically-grouped batch that runs within a retryable write but carries no retryable
// statements is not itself retryable: it commits successfully and replicates as a plain atomic
// applyOps with no session metadata.
TEST_F(BatchedWriteOutputsTest, RetryableSessionAtomicBatchWithoutStatementIdsIsNotRetryable) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    resetOplogAndTransactions(opCtx);

    std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
    beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);

    // Two ops with no statement ids, so the batch is a multi-op applyOps (not the single-op fast
    // path) and carries no retryable statements despite running within a retryable write.
    std::vector<InsertStatement> toInsert;
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 0));
    toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 1));

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            toInsert.begin(),
            toInsert.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
    auto entry = assertGet(OplogEntry::parse(oplogs.back()));

    // Replicates as a plain atomic applyOps: no retryable multiOpType tag and no session metadata,
    // despite running within a retryable write.
    EXPECT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
    EXPECT_FALSE(entry.getMultiOpType().has_value());
    EXPECT_FALSE(entry.getSessionId().has_value());
    EXPECT_FALSE(entry.getTxnNumber().has_value());

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(2u, innerEntries.size());
    EXPECT_EQ(0, innerEntries[0].getStatementIds().size());
    EXPECT_EQ(0, innerEntries[1].getStatementIds().size());
}

TEST_F(BatchedWriteOutputsTest, NonRetryableSingleOpAtomicBatchDoesNotWriteTxnRecord) {
    // The fast path is selected purely by operation count, so every grouping mode reaches it.
    // Which mode a plain WUOW is promoted to depends on whether the enclosing operation carries a
    // txnNumber, so cover all of them.
    for (auto groupType : {WriteUnitOfWork::atomicGroup, WriteUnitOfWork::nonAtomicGroup}) {
        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();
        reset(opCtx, _nss);
        resetOplogAndTransactions(opCtx);

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);
        const auto sessionId = *opCtx->getLogicalSessionId();

        const auto doc = BSON("_id" << 0);
        {
            AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
            WriteUnitOfWork wuow(opCtx, groupType);
            const auto& documentKey = getDocumentKey(*autoColl, doc);
            OplogDeleteEntryArgs args;
            opCtx->getServiceContext()->getOpObserver()->onDelete(
                opCtx, *autoColl, kUninitializedStmtId, doc, documentKey, args);
            wuow.commit();
        }

        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
        auto entry = assertGet(OplogEntry::parse(oplogs.back()));
        ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kDelete);

        // setInitializedStatementIds() dropped kUninitializedStmtId, so the entry reaches
        // onBatchedWriteCommit with an empty statement id list.
        EXPECT_EQ(0, entry.getStatementIds().size());

        // Carrying no transaction chain info is correct for a non-retryable write.
        EXPECT_FALSE(entry.getPrevWriteOpTimeInTransaction().has_value());
        EXPECT_FALSE(entry.getSessionId().has_value());
        EXPECT_FALSE(entry.getTxnNumber().has_value());

        auto configTransactions = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kSessionTransactionsTableNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto txnRecord = Helpers::findOneForTesting(opCtx,
                                                    configTransactions,
                                                    BSON("_id" << sessionId.toBSON()),
                                                    /*invariantOnError=*/false);
        EXPECT_TRUE(txnRecord.isEmpty())
            << "a non-retryable grouped write recorded a session lastWriteOpTime referencing an "
               "oplog entry with no prevOpTime (groupType "
            << static_cast<int>(groupType) << "): " << txnRecord;
    }
}

TEST_F(BatchedWriteOutputsTest, NonRetryableMultiOpBatchDoesNotWriteTxnRecord) {
    for (auto groupType : {WriteUnitOfWork::atomicGroup, WriteUnitOfWork::nonAtomicGroup}) {
        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();
        reset(opCtx, _nss);
        resetOplogAndTransactions(opCtx);

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, contextSession);
        const auto sessionId = *opCtx->getLogicalSessionId();

        std::vector<InsertStatement> toInsert;
        toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 0));
        toInsert.emplace_back(kUninitializedStmtId, BSON("_id" << 1));
        {
            AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
            WriteUnitOfWork wuow(opCtx, groupType);
            opCtx->getServiceContext()->getOpObserver()->onInserts(
                opCtx,
                *autoColl,
                toInsert.begin(),
                toInsert.end(),
                /*recordIds=*/{},
                /*fromMigrate=*/std::vector<bool>(toInsert.size(), false),
                /*defaultFromMigrate=*/false);
            wuow.commit();
        }

        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 1);
        auto entry = assertGet(OplogEntry::parse(oplogs.back()));
        ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);
        EXPECT_FALSE(entry.getPrevWriteOpTimeInTransaction().has_value());

        auto configTransactions = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kSessionTransactionsTableNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto txnRecord = Helpers::findOneForTesting(opCtx,
                                                    configTransactions,
                                                    BSON("_id" << sessionId.toBSON()),
                                                    /*invariantOnError=*/false);
        EXPECT_TRUE(txnRecord.isEmpty())
            << "multi-op groupType " << static_cast<int>(groupType) << ": " << txnRecord;
    }
}

// Test to make sure vectored inserts work if the vectored inserts don't fit into an applyOps.  This
// should never happen except in tests which specifically set the batching parameters, but it makes
// the code simpler to assume it does happen, and testing that it works is simpler and more reliable
// than testing that it can't happen.
TEST_F(BatchedWriteOutputsTest, TestRetryableVectoredInsertMultiApplyOpsGrouping) {
    constexpr int kMaxDocsInBatch = 2;
    // This test expects the docsToInsert0 to be two batches long, and docsToInsert1 to fit in one
    // batch.
    unittest::ServerParameterGuard batchReducer("maxNumberOfBatchedOperationsInSingleOplogEntry",
                                                kMaxDocsInBatch);
    const BSONObj docsToInsert0[] = {
        BSON("_id" << 0 << "a" << 10),
        BSON("_id" << 1 << "a" << 11),
        BSON("_id" << 2 << "a" << 12),
    };
    constexpr size_t nDocsToInsert0 = sizeof(docsToInsert0) / sizeof(docsToInsert0[0]);

    const BSONObj docsToInsert1[] = {
        BSON("_id" << 3 << "a" << 13),
        BSON("_id" << 4 << "a" << 14),
    };
    constexpr size_t nDocsToInsert1 = sizeof(docsToInsert1) / sizeof(docsToInsert1[0]);

    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    {
        std::unique_ptr<MongoDSessionCatalog::Session> session;
        beginRetryableWriteWithTxnNumber(opCtx, TxnNumber(1), session);
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow0(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts0;

        for (size_t i = 0; i < nDocsToInsert0; i++) {
            inserts0.emplace_back(i, docsToInsert0[i]);
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts0.begin(),
            inserts0.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts0.size(), false),
            /*defaultFromMigrate=*/false);
        wuow0.commit();

        WriteUnitOfWork wuow1(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts1;

        for (size_t i = 0; i < nDocsToInsert1; i++) {
            inserts1.emplace_back(i + nDocsToInsert0, docsToInsert1[i]);
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts1.begin(),
            inserts1.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
            /*defaultFromMigrate=*/false);
        wuow1.commit();
    }

    // Retrieve the oplog entries.  We did two batched WriteUnitsOfWork, but the first was too big,
    // so we expect 3.
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 3);
    auto firstOplogEntry = oplogs.front();
    auto firstOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.front()));
    auto middleOplogEntry = oplogs[1];
    auto middleOplogEntryParsed = assertGet(OplogEntry::parse(oplogs[1]));
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    // Each batch consists of an applyOps, whose array contains all inserts issued within the
    // WUOW.
    ASSERT(firstOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT(middleOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    // The prevOpTime field should be present but null for the first applyOps.
    ASSERT_EQ(firstOplogEntryParsed.getPrevWriteOpTimeInTransaction(), repl::OpTime());
    // The prevOpTime field should be present for the middle applyOps, and point to the first
    // one.
    ASSERT_EQ(middleOplogEntryParsed.getPrevWriteOpTimeInTransaction(),
              firstOplogEntryParsed.getOpTime());
    // The prevOpTime field should be present for the last applyOps, and point to the middle
    // one.
    ASSERT_EQ(lastOplogEntryParsed.getPrevWriteOpTimeInTransaction(),
              middleOplogEntryParsed.getOpTime());
    // The multiOpType field should be present for the first applyOps.
    ASSERT_EQ(firstOplogEntryParsed.getMultiOpType(),
              repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);
    // The multiOpType field should be present for the second applyOps.
    ASSERT_EQ(middleOplogEntryParsed.getMultiOpType(),
              repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);
    // The multiOpType field should be present for the third applyOps.
    ASSERT_EQ(lastOplogEntryParsed.getMultiOpType(),
              repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);
    // Partial transaction fields should not be present
    ASSERT_FALSE(firstOplogEntryParsed.isPartialTransaction());
    ASSERT_FALSE(middleOplogEntryParsed.isPartialTransaction());
    ASSERT_FALSE(lastOplogEntryParsed.isPartialTransaction());
    // There should be no statement IDs on the applyOps, only the operations.
    ASSERT(firstOplogEntryParsed.getStatementIds().empty());
    ASSERT(middleOplogEntryParsed.getStatementIds().empty());
    ASSERT(lastOplogEntryParsed.getStatementIds().empty());
    // Operations should contain the inserts we did.
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        firstOplogEntryParsed, firstOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), kMaxDocsInBatch);
    for (size_t opIdx = 0; opIdx < kMaxDocsInBatch; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert0[opIdx]);
    }

    innerEntries.clear();
    repl::ApplyOps::extractOperationsTo(
        middleOplogEntryParsed, middleOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), nDocsToInsert0 - kMaxDocsInBatch);
    for (size_t opIdx = 0; opIdx < nDocsToInsert0 - kMaxDocsInBatch; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT_EQ(innerEntry.getStatementIds(), std::vector{StmtId(kMaxDocsInBatch + opIdx)});
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert0[kMaxDocsInBatch + opIdx]);
    }

    innerEntries.clear();
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    for (size_t opIdx = 0; opIdx < nDocsToInsert1; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT_EQ(innerEntry.getStatementIds(), std::vector{StmtId(nDocsToInsert0 + opIdx)});
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert1[opIdx]);
    }
}

int64_t readApplyOpsChainsTotal(otel::metrics::OtelMetricsCapturer& capturer) {
    return capturer.readInt64Counter(otel::metrics::MetricNames::kBatchedWriteApplyOpsChainsTotal);
}

int64_t readApplyOpsChainsWithContainerOps(otel::metrics::OtelMetricsCapturer& capturer) {
    return capturer.readInt64Counter(
        otel::metrics::MetricNames::kBatchedWriteApplyOpsChainsWithContainerOps);
}

// A batched write too large for a single applyOps entry increments the
// batchedWrites.applyOpsChains.total metric once, on both the plain and retryable write paths.
TEST_F(BatchedWriteOutputsTest, ApplyOpsChainsMetricIncrementsOnMultiApplyOps) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    auto runScenario = [&](bool retryable) {
        const auto before = readApplyOpsChainsTotal(capturer);
        const auto withContainerOpsBefore = readApplyOpsChainsWithContainerOps(capturer);

        // max=2 ops/entry with 3 inserts forces the batch across multiple applyOps entries.
        unittest::ServerParameterGuard batchReducer(
            "maxNumberOfBatchedOperationsInSingleOplogEntry", 2);

        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();
        reset(opCtx, _nss);
        reset(opCtx, NamespaceString::kRsOplogNamespace);

        std::unique_ptr<MongoDSessionCatalog::Session> session;
        if (retryable) {
            beginRetryableWriteWithTxnNumber(opCtx, TxnNumber(1), session);
        }

        {
            AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
            WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::nonAtomicGroup);
            std::vector<InsertStatement> inserts;
            for (int i = 0; i < 3; i++) {
                // stmtIds only belong on the retryable path.
                inserts.push_back(retryable ? InsertStatement(i, BSON("_id" << i))
                                            : InsertStatement(BSON("_id" << i)));
            }
            opCtx->getServiceContext()->getOpObserver()->onInserts(
                opCtx,
                *autoColl,
                inserts.begin(),
                inserts.end(),
                /*recordIds=*/{},
                /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
                /*defaultFromMigrate=*/false);
            wuow.commit();
        }

        EXPECT_EQ(readApplyOpsChainsTotal(capturer), before + 1) << "retryable=" << retryable;
        // No container op was staged, so the withContainerOps subset counter is untouched.
        EXPECT_EQ(readApplyOpsChainsWithContainerOps(capturer), withContainerOpsBefore)
            << "retryable=" << retryable;
    };

    runScenario(/*retryable=*/false);
    runScenario(/*retryable=*/true);
}

// The metric increments once when an oversized retryable batched write is split into an
// applyOps chain.
TEST_F(BatchedWriteOutputsTest, ApplyOpsChainsMetricIncrementsOnRetryableAtomicWriteChain) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    const auto before = readApplyOpsChainsTotal(capturer);

    unittest::ServerParameterGuard largeBatch("featureFlagLargeBatchedOperations", true);
    // max=1 op/entry splits the batch into a chain of one-op entries.
    unittest::ServerParameterGuard countLimit("maxNumberOfBatchedOperationsInSingleOplogEntry", 1);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    resetOplogAndTransactions(opCtx);

    std::unique_ptr<MongoDSessionCatalog::Session> session;
    beginRetryableWriteWithTxnNumber(opCtx, /*txnNumber=*/0, session);

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        // Exactly one op carries a stmtId, as a retryable batch requires.
        std::vector<InsertStatement> inserts;
        for (int i = 0; i < 3; i++) {
            inserts.emplace_back(i == 0 ? StmtId(0) : kUninitializedStmtId, BSON("_id" << i));
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts.begin(),
            inserts.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    EXPECT_EQ(readApplyOpsChainsTotal(capturer), before + 1);
}

// The metric increments once when an oversized non-retryable one-shot batched write is split
// into an applyOps chain.
TEST_F(BatchedWriteOutputsTest, ApplyOpsChainsMetricIncrementsOnTransactionBatch) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    const auto before = readApplyOpsChainsTotal(capturer);

    unittest::ServerParameterGuard largeBatch("featureFlagLargeBatchedOperations", true);
    // max=1 op/entry splits the batch into a chain of one-op entries.
    unittest::ServerParameterGuard countLimit("maxNumberOfBatchedOperationsInSingleOplogEntry", 1);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        // A non-retryable batch carries no session, so the inserts carry no stmtId.
        std::vector<InsertStatement> inserts;
        for (int i = 0; i < 3; i++) {
            inserts.emplace_back(BSON("_id" << i));
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts.begin(),
            inserts.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    EXPECT_EQ(readApplyOpsChainsTotal(capturer), before + 1);
}

// A batched write that fits in a single applyOps entry does not increment the metric.
TEST_F(BatchedWriteOutputsTest, ApplyOpsChainsMetricDoesNotIncrementForSingleEntryBatch) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    const auto before = readApplyOpsChainsTotal(capturer);

    // Roomy limit: the inserts fit in one applyOps entry, so no chain forms.
    unittest::ServerParameterGuard batchReducer("maxNumberOfBatchedOperationsInSingleOplogEntry",
                                                10);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts;
        for (int i = 0; i < 3; i++) {
            inserts.emplace_back(BSON("_id" << i));
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts.begin(),
            inserts.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
            /*defaultFromMigrate=*/false);
        wuow.commit();
    }

    EXPECT_EQ(readApplyOpsChainsTotal(capturer), before);
}

// A split batch carrying an index build side-table (container) write increments the
// withContainerOps counter, in addition to the total.
TEST_F(BatchedWriteOutputsTest, ApplyOpsChainsMetricCountsContainerWrites) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    const auto withContainerOpsBefore = readApplyOpsChainsWithContainerOps(capturer);
    const auto totalBefore = readApplyOpsChainsTotal(capturer);

    // max=2 ops/entry: two collection inserts plus a container write span multiple applyOps
    // entries.
    unittest::ServerParameterGuard batchReducer("maxNumberOfBatchedOperationsInSingleOplogEntry",
                                                2);

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    const char kContainerValue[] = {'v'};
    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::nonAtomicGroup);
        auto* opObserver = opCtx->getServiceContext()->getOpObserver();
        std::vector<InsertStatement> inserts{InsertStatement(BSON("_id" << 0)),
                                             InsertStatement(BSON("_id" << 1))};
        opObserver->onInserts(opCtx,
                              *autoColl,
                              inserts.begin(),
                              inserts.end(),
                              /*recordIds=*/{},
                              /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
                              /*defaultFromMigrate=*/false);
        // A container (index build side-table) write staged in the same batch.
        opObserver->onContainerInsert(
            opCtx, "sideWritesIdent", int64_t{0}, std::span<const char>(kContainerValue));
        wuow.commit();
    }

    EXPECT_EQ(readApplyOpsChainsWithContainerOps(capturer), withContainerOpsBefore + 1);
    EXPECT_EQ(readApplyOpsChainsTotal(capturer), totalBefore + 1);
}

// Test to make sure vectored inserts work if the vectored inserts don't fit into an applyOps.  This
// should never happen except in tests which specifically set the batching parameters, but it makes
// the code simpler to assume it does happen, and testing that it works is simpler and more reliable
// than testing that it can't happen.  This tests the non-retryable case, in which case the oplog
// entries should not be linked at all.
TEST_F(BatchedWriteOutputsTest, TestNonRetryableVectoredInsertMultiApplyOpsGrouping) {
    constexpr int kMaxDocsInBatch = 2;
    // This test expects the docsToInsert0 to be two batches long, and docsToInsert1 to fit in one
    // batch.
    unittest::ServerParameterGuard batchReducer("maxNumberOfBatchedOperationsInSingleOplogEntry",
                                                kMaxDocsInBatch);
    const BSONObj docsToInsert0[] = {
        BSON("_id" << 0 << "a" << 10),
        BSON("_id" << 1 << "a" << 11),
        BSON("_id" << 2 << "a" << 12),
    };
    constexpr size_t nDocsToInsert0 = sizeof(docsToInsert0) / sizeof(docsToInsert0[0]);

    const BSONObj docsToInsert1[] = {
        BSON("_id" << 3 << "a" << 13),
        BSON("_id" << 4 << "a" << 14),
    };
    constexpr size_t nDocsToInsert1 = sizeof(docsToInsert1) / sizeof(docsToInsert1[0]);

    // Setup.
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    {
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow0(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts0;

        for (size_t i = 0; i < nDocsToInsert0; i++) {
            inserts0.emplace_back(docsToInsert0[i]);
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts0.begin(),
            inserts0.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts0.size(), false),
            /*defaultFromMigrate=*/false);
        wuow0.commit();

        WriteUnitOfWork wuow1(opCtx, WriteUnitOfWork::nonAtomicGroup);
        std::vector<InsertStatement> inserts1;

        for (size_t i = 0; i < nDocsToInsert1; i++) {
            inserts1.emplace_back(docsToInsert1[i]);
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts1.begin(),
            inserts1.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
            /*defaultFromMigrate=*/false);
        wuow1.commit();
    }

    // Retrieve the oplog entries.  We did two batched WriteUnitsOfWork, but the first was too big,
    // so we expect 3.
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 3);
    auto firstOplogEntry = oplogs.front();
    auto firstOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.front()));
    auto middleOplogEntry = oplogs[1];
    auto middleOplogEntryParsed = assertGet(OplogEntry::parse(oplogs[1]));
    auto lastOplogEntry = oplogs.back();
    auto lastOplogEntryParsed = assertGet(OplogEntry::parse(oplogs.back()));

    // Each batch consists of an applyOps, whose array contains all inserts issued within the
    // WUOW.
    ASSERT(firstOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT(middleOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT(lastOplogEntryParsed.getCommandType() == OplogEntry::CommandType::kApplyOps);
    // The prevOpTime field should be absent for all three entries.
    ASSERT_FALSE(firstOplogEntryParsed.getPrevWriteOpTimeInTransaction());
    ASSERT_FALSE(middleOplogEntryParsed.getPrevWriteOpTimeInTransaction());
    ASSERT_FALSE(lastOplogEntryParsed.getPrevWriteOpTimeInTransaction());
    // The multiOpType field should be absent for all entries.
    ASSERT_FALSE(firstOplogEntryParsed.getMultiOpType());
    // The multiOpType field should be present for the second applyOps.
    ASSERT_FALSE(middleOplogEntryParsed.getMultiOpType());
    // The multiOpType field should be present for the third applyOps.
    ASSERT_FALSE(lastOplogEntryParsed.getMultiOpType());
    // Partial transaction fields should not be present
    ASSERT_FALSE(firstOplogEntryParsed.isPartialTransaction());
    ASSERT_FALSE(middleOplogEntryParsed.isPartialTransaction());
    ASSERT_FALSE(lastOplogEntryParsed.isPartialTransaction());
    // There should be no statement IDs on the applyOps, only the operations.
    ASSERT(firstOplogEntryParsed.getStatementIds().empty());
    ASSERT(middleOplogEntryParsed.getStatementIds().empty());
    ASSERT(lastOplogEntryParsed.getStatementIds().empty());
    // Operations should contain the inserts we did.
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        firstOplogEntryParsed, firstOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), kMaxDocsInBatch);
    for (size_t opIdx = 0; opIdx < kMaxDocsInBatch; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert0[opIdx]);
    }

    innerEntries.clear();
    repl::ApplyOps::extractOperationsTo(
        middleOplogEntryParsed, middleOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), nDocsToInsert0 - kMaxDocsInBatch);
    for (size_t opIdx = 0; opIdx < nDocsToInsert0 - kMaxDocsInBatch; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT(innerEntry.getStatementIds().empty());
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert0[kMaxDocsInBatch + opIdx]);
    }

    innerEntries.clear();
    repl::ApplyOps::extractOperationsTo(
        lastOplogEntryParsed, lastOplogEntryParsed.getEntry().toBSON(), &innerEntries);
    for (size_t opIdx = 0; opIdx < nDocsToInsert1; opIdx++) {
        const auto innerEntry = innerEntries[opIdx];
        ASSERT(innerEntry.getCommandType() == OplogEntry::CommandType::kNotCommand);
        ASSERT(innerEntry.getOpType() == repl::OpTypeEnum::kInsert);
        ASSERT(innerEntry.getNss() == _nss);
        ASSERT(innerEntry.getStatementIds().empty());
        ASSERT_BSONOBJ_EQ(innerEntry.getObject(), docsToInsert1[opIdx]);
    }
}

// Test that oplog entry is not wrapped in applyOps when grouping is enabled. Provide a function
// which will create an oplog entry.
void BatchedWriteOutputsTest::testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(
    auto opLoggingFn, bool isRetryable) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    reset(opCtx, NamespaceString::kSessionTransactionsTableNamespace);

    {
        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        auto stmtId = kUninitializedStmtId;
        if (isRetryable) {
            beginRetryableWriteWithTxnNumber(opCtx, TxnNumber(1), contextSession);
            stmtId = StmtId(0);
        }

        // Execution operation without grouping to get the expected oplog entry.
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        opLoggingFn(opCtx, autoColl, stmtId);
        wuow.commit();
    }

    {
        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        auto stmtId = kUninitializedStmtId;
        if (isRetryable) {
            beginRetryableWriteWithTxnNumber(opCtx, TxnNumber(2), contextSession);
            stmtId = StmtId(0);
        }

        // Execute same operation but grouped.
        AutoGetCollection autoColl(opCtx, _nss, MODE_IX);
        WriteUnitOfWork wuowGrouped(opCtx, WriteUnitOfWork::nonAtomicGroup);
        opLoggingFn(opCtx, autoColl, stmtId);
        wuowGrouped.commit();
    }

    // Retrieve the oplog entries. Implicitly asserts that there are two oplog entries: one
    // for each call to "opLoggingFn".
    std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, 2);
    auto oplogEntry1 = oplogs[0].removeFields({"ts", "wall"});
    auto oplogEntry2 = oplogs[1].removeFields({"ts", "wall"});
    if (isRetryable) {
        ASSERT_EQ(oplogEntry1.getIntField("txnNumber"), 1);
        ASSERT_EQ(oplogEntry2.getIntField("txnNumber"), 2);
        // Confirm that lsid was set for retryable write.
        ASSERT_FALSE(oplogEntry1.getObjectField("lsid").isEmpty());
        ASSERT_FALSE(oplogEntry2.getObjectField("lsid").isEmpty());
        // Remove lsid and txnNumber because they are expected to be different for these two oplog
        // entries.
        oplogEntry1 = oplogEntry1.removeFields({"lsid", "txnNumber"});
        oplogEntry2 = oplogEntry2.removeFields({"lsid", "txnNumber"});
    }
    // Check that both oplog entries other than the timestamp and wall clock time are identical.
    ASSERT_BSONOBJ_EQ(oplogEntry1, oplogEntry2);
}

INSTANTIATE_TEST_SUITE_P(, BatchedWriteOutputsTest, testing::Values(false, true));

TEST_P(BatchedWriteOutputsTest, TestSingleInsertIsNotInApplyOps) {
    testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(
        [&](OperationContext* opCtx, const AutoGetCollection& autoColl, StmtId stmtId) {
            std::vector<InsertStatement> inserts;
            inserts.emplace_back(stmtId, BSON("_id" << 0 << "a" << 10));
            opCtx->getServiceContext()->getOpObserver()->onInserts(
                opCtx,
                *autoColl,
                inserts.begin(),
                inserts.end(),
                /*recordIds=*/{},
                /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
                /*defaultFromMigrate=*/false);
        },
        /*isRetryable=*/GetParam());
}

TEST_P(BatchedWriteOutputsTest, TestSingleDeleteIsNotInApplyOps) {
    testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(
        [&](OperationContext* opCtx, const AutoGetCollection& autoColl, StmtId stmtId) {
            auto doc = BSON("_id" << 0 << "a" << 10);
            opCtx->getServiceContext()->getOpObserver()->onDelete(
                opCtx, *autoColl, stmtId, doc, getDocumentKey(*autoColl, doc), {});
        },
        /*isRetryable=*/GetParam());
}

TEST_P(BatchedWriteOutputsTest, TestSingleUpdateIsNotInApplyOps) {
    testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(
        [&](OperationContext* opCtx, const AutoGetCollection& autoColl, StmtId stmtId) {
            const auto criteria = BSON("_id" << 0);
            // Create a fake preImageDoc; the tested code path does not care about this
            // value.
            const auto preImageDoc = criteria;
            CollectionUpdateArgs updateArgs{preImageDoc};
            updateArgs.criteria = criteria;
            updateArgs.updatedDoc = BSON("_id" << 0 << "data"
                                               << "x");
            updateArgs.update = BSON("$set" << BSON("data" << "x"));
            updateArgs.mustCheckExistenceForInsertOperations = true;
            updateArgs.stmtIds = {stmtId};
            OplogUpdateEntryArgs update(&updateArgs, *autoColl);

            opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, update);
        },
        /*isRetryable=*/GetParam());
}

TEST_F(BatchedWriteOutputsTest, TestSingleContainerInsertIsNotInApplyOps) {
    testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(
        [&](OperationContext* opCtx, const AutoGetCollection& autoColl, StmtId stmtId) {
            auto ident = "ident";
            int64_t key = 100;
            std::string value = "things";
            opCtx->getServiceContext()->getOpObserver()->onContainerInsert(
                opCtx, ident, key, value);
        },
        /*isRetryable=*/false);
}

TEST_F(BatchedWriteOutputsTest, TestSingleContainerDeleteIsNotInApplyOps) {
    testBatchedWriteSingleOplogEntryIsNotWrappedInApplyOps(
        [&](OperationContext* opCtx, const AutoGetCollection& autoColl, StmtId stmtId) {
            auto ident = "ident";
            int64_t key = 100;

            opCtx->getServiceContext()->getOpObserver()->onContainerDelete(opCtx, ident, key);
        },
        /*isRetryable=*/false);
}

repl::OplogEntry BatchedWriteOutputsTest::commitBatchedInserts(
    OperationContext* opCtx, const CollectionPtr& coll, const std::vector<bool>& fromMigrateFlags) {
    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::nonAtomicGroup);
    ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());

    std::vector<InsertStatement> inserts;
    for (size_t i = 0; i < fromMigrateFlags.size(); ++i) {
        inserts.emplace_back(BSON("_id" << static_cast<int>(i)));
    }
    bool allFromMigrate =
        std::all_of(fromMigrateFlags.begin(), fromMigrateFlags.end(), [](bool v) { return v; });

    opCtx->getServiceContext()->getOpObserver()->onInserts(opCtx,
                                                           coll,
                                                           inserts.begin(),
                                                           inserts.end(),
                                                           /*recordIds=*/{},
                                                           /*fromMigrate=*/fromMigrateFlags,
                                                           /*defaultFromMigrate=*/allFromMigrate);
    wuow.commit();

    auto oplogs = getNOplogEntries(opCtx, 1);
    auto oplogEntry = unittest::assertGet(repl::OplogEntry::parse(oplogs.back()));
    ASSERT(oplogEntry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps);
    return oplogEntry;
}

// Extracts sub-operations from an applyOps entry and verifies each sub-op's fromMigrate
// value matches the expected flags.
void assertSubOpsFromMigrate(const repl::OplogEntry& applyOpsEntry,
                             const std::vector<bool>& expectedFromMigrate) {
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        applyOpsEntry, applyOpsEntry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), expectedFromMigrate.size());
    for (size_t i = 0; i < expectedFromMigrate.size(); ++i) {
        ASSERT_EQ(innerEntries[i].getFromMigrate().value_or(false), expectedFromMigrate[i])
            << "Mismatch at sub-op index " << i;
    }
}

// Test that the applyOps wrapper's fromMigrate flag and per-sub-op fromMigrate values are correct
// for all-true, mixed, and all-false cases.
TEST_F(BatchedWriteOutputsTest, TestApplyOpsFromMigrateAllTrue) {
    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    std::vector<bool> flags = {true, true, true};
    auto oplogEntry = commitBatchedInserts(opCtx, *autoColl, flags);

    ASSERT_TRUE(oplogEntry.getFromMigrate().value_or(false));
    assertSubOpsFromMigrate(oplogEntry, flags);
}

TEST_F(BatchedWriteOutputsTest, TestApplyOpsFromMigrateMixed) {
    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    std::vector<bool> flags = {false, true, false};
    auto oplogEntry = commitBatchedInserts(opCtx, *autoColl, flags);

    ASSERT_FALSE(oplogEntry.getFromMigrate().value_or(false));
    assertSubOpsFromMigrate(oplogEntry, flags);
}

TEST_F(BatchedWriteOutputsTest, TestApplyOpsFromMigrateAllFalse) {
    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    std::vector<bool> flags = {false, false};
    auto oplogEntry = commitBatchedInserts(opCtx, *autoColl, flags);

    ASSERT_FALSE(oplogEntry.getFromMigrate().value_or(false));
    assertSubOpsFromMigrate(oplogEntry, flags);
}

// Test that multiple OpObserver calls with different fromMigrate values in the same WUOW
// are handled correctly. The applyOps.fromMigrate flag should be false if ANY operation
// is not fromMigrate.
TEST_F(BatchedWriteOutputsTest, TestMultipleOpObserverCallsWithMixedFromMigrate) {
    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());

    auto batchInsert = [&](std::vector<BSONObj> docs, bool fromMigrate) {
        std::vector<InsertStatement> inserts;
        for (auto& doc : docs) {
            inserts.emplace_back(std::move(doc));
        }
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx,
            *autoColl,
            inserts.begin(),
            inserts.end(),
            /*recordIds=*/{},
            /*fromMigrate=*/std::vector<bool>(inserts.size(), fromMigrate),
            /*defaultFromMigrate=*/fromMigrate);
    };

    batchInsert({BSON("_id" << 1), BSON("_id" << 2)}, /*fromMigrate=*/true);
    batchInsert({BSON("_id" << 3), BSON("_id" << 4)}, /*fromMigrate=*/false);
    batchInsert({BSON("_id" << 5)}, /*fromMigrate=*/true);
    wuow.commit();

    auto oplogs = getNOplogEntries(opCtx, 1);
    auto oplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
    ASSERT(oplogEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT_FALSE(oplogEntry.getFromMigrate());
    assertSubOpsFromMigrate(oplogEntry, {true, true, false, false, true});
}

// Test that different operation types (insert, update, delete) with mixed fromMigrate flags
// are handled correctly in the same batch.
TEST_F(BatchedWriteOutputsTest, TestMixedOperationTypesWithMixedFromMigrate) {
    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();
    reset(opCtx, _nss);
    reset(opCtx, NamespaceString::kRsOplogNamespace);
    AutoGetCollection autoColl(opCtx, _nss, MODE_IX);

    WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
    ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());

    // Insert with fromMigrate=true.
    {
        std::vector<InsertStatement> inserts;
        inserts.emplace_back(BSON("_id" << 1));
        opCtx->getServiceContext()->getOpObserver()->onInserts(opCtx,
                                                               *autoColl,
                                                               inserts.begin(),
                                                               inserts.end(),
                                                               /*recordIds=*/{},
                                                               /*fromMigrate=*/{true},
                                                               /*defaultFromMigrate=*/true);
    }

    // Delete with fromMigrate=false.
    {
        OplogDeleteEntryArgs args;
        args.fromMigrate = false;
        auto doc = BSON("_id" << 2);
        opCtx->getServiceContext()->getOpObserver()->onDelete(
            opCtx, *autoColl, kUninitializedStmtId, doc, getDocumentKey(*autoColl, doc), args);
    }

    // Update with fromMigrate=true.
    {
        const auto preImageDoc = BSON("_id" << 3);
        CollectionUpdateArgs collUpdateArgs{preImageDoc};
        collUpdateArgs.criteria = preImageDoc;
        collUpdateArgs.update = BSON("$set" << BSON("data" << "x"));
        collUpdateArgs.source = OperationSource::kFromMigrate;
        auto args = OplogUpdateEntryArgs(&collUpdateArgs, *autoColl);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, args);
    }

    wuow.commit();

    auto oplogs = getNOplogEntries(opCtx, 1);
    auto oplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
    ASSERT(oplogEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT_FALSE(oplogEntry.getFromMigrate());

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(oplogEntry, oplogEntry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 3);
    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kInsert);
    ASSERT_TRUE(innerEntries[0].getFromMigrate());
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kDelete);
    ASSERT_FALSE(innerEntries[1].getFromMigrate());
    ASSERT_EQ(innerEntries[2].getOpType(), repl::OpTypeEnum::kUpdate);
    ASSERT_TRUE(innerEntries[2].getFromMigrate());
}

// Test that batched updates with mixed fromMigrate flags only record pre-images for
// non-fromMigrate operations. This exercises the primary write path through
// writeChangeStreamPreImagesForApplyOpsEntry.
TEST_F(BatchedWriteOutputsTest, TestBatchedWritePreImagesWithMixedFromMigrate) {
    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();

    // Register the ChangeStreamPreImagesOpObserver to handle pre-image recording.
    opObserverRegistry()->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    // Create the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(opCtx).createPreImagesCollection(opCtx);

    // Create a collection with pre-images enabled.
    const auto preImageNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "preimage_coll");
    const auto preImageUuid = UUID::gen();
    writeConflictRetry(opCtx, "createCollection", preImageNss, [&] {
        shard_role_details::getRecoveryUnit(opCtx)->setTimestampReadSource(
            RecoveryUnit::ReadSource::kNoTimestamp);
        shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
        WriteUnitOfWork wunit(opCtx);
        AutoGetCollection collRaii(opCtx, preImageNss, MODE_X);
        auto db = collRaii.ensureDbExists(opCtx);
        CollectionOptions opts;
        opts.uuid = preImageUuid;
        opts.changeStreamPreAndPostImagesOptions.setEnabled(true);
        invariant(db->createCollection(opCtx, preImageNss, opts));
        wunit.commit();
    });
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    // Helper to build a batched update with a given fromMigrate source.
    auto batchUpdate =
        [&](OperationContext* opCtx, const CollectionPtr& coll, int id, OperationSource source) {
            const auto preImageDoc = BSON("_id" << id << "x" << 0);
            CollectionUpdateArgs collUpdateArgs{preImageDoc};
            collUpdateArgs.criteria = BSON("_id" << id);
            collUpdateArgs.update = BSON("$set" << BSON("x" << id));
            collUpdateArgs.updatedDoc = BSON("_id" << id << "x" << id);
            collUpdateArgs.source = source;
            collUpdateArgs.changeStreamPreAndPostImagesEnabledForCollection = true;
            auto args = OplogUpdateEntryArgs(&collUpdateArgs, coll);
            opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, args);
        };

    // Batched updates: doc0 is NOT fromMigrate, doc1 IS fromMigrate.
    {
        AutoGetCollection autoColl(opCtx, preImageNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());

        batchUpdate(opCtx, *autoColl, 0, OperationSource::kStandard);
        batchUpdate(opCtx, *autoColl, 1, OperationSource::kFromMigrate);
        wuow.commit();
    }

    auto oplogs = getNOplogEntries(opCtx, 1);
    auto oplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
    ASSERT(oplogEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT_FALSE(oplogEntry.getFromMigrate().value_or(false));

    // Pre-image for doc0 (non-fromMigrate): should exist.
    {
        BSONObj container;
        ChangeStreamPreImageId preImageId0{preImageUuid, oplogEntry.getOpTime().getTimestamp(), 0};
        auto preImage = getChangeStreamPreImage(opCtx, preImageId0, &container);
        ASSERT_BSONOBJ_EQ(preImage.getPreImage(), BSON("_id" << 0 << "x" << 0));
    }

    // Pre-image for doc1 (fromMigrate): should NOT exist.
    {
        auto preImagesCollection = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kChangeStreamPreImagesNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        ChangeStreamPreImageId preImageId1{preImageUuid, oplogEntry.getOpTime().getTimestamp(), 1};
        auto doc = Helpers::findOneForTesting(opCtx,
                                              preImagesCollection,
                                              BSON("_id" << preImageId1.toBSON()),
                                              /*invariantOnError=*/false);
        ASSERT_TRUE(doc.isEmpty()) << "Pre-image should NOT be recorded for fromMigrate operation";
    }
}

// A batched write to a tenant-scoped collection with pre-images enabled carries a nonempty
// 'tid' on its operations. This exercises the applyOps chain pre-image helper
// (writeChangeStreamPreImagesForApplyOpsEntry).
TEST_F(BatchedWriteOutputsTest, TestBatchedWritePreImagesForTenantScopedCollection) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    auto opCtxRaii = cc().makeOperationContext();
    auto* opCtx = opCtxRaii.get();

    // Register the ChangeStreamPreImagesOpObserver to handle pre-image recording.
    opObserverRegistry()->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    // Create the pre-images collection.
    ChangeStreamPreImagesCollectionManager::get(opCtx).createPreImagesCollection(opCtx);

    // Create a tenant-scoped collection with pre-images enabled.
    const TenantId tenantId{OID::gen()};
    const auto preImageNss =
        NamespaceString::createNamespaceString_forTest(tenantId, "test", "tenant_preimage_coll");
    const auto preImageUuid = UUID::gen();
    writeConflictRetry(opCtx, "createCollection", preImageNss, [&] {
        shard_role_details::getRecoveryUnit(opCtx)->setTimestampReadSource(
            RecoveryUnit::ReadSource::kNoTimestamp);
        shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
        WriteUnitOfWork wunit(opCtx);
        AutoGetCollection collRaii(opCtx, preImageNss, MODE_X);
        auto db = collRaii.ensureDbExists(opCtx);
        CollectionOptions opts;
        opts.uuid = preImageUuid;
        opts.changeStreamPreAndPostImagesOptions.setEnabled(true);
        invariant(db->createCollection(opCtx, preImageNss, opts));
        wunit.commit();
    });
    reset(opCtx, NamespaceString::kRsOplogNamespace);

    auto batchUpdate = [&](OperationContext* opCtx, const CollectionPtr& coll, int id) {
        const auto preImageDoc = BSON("_id" << id << "x" << 0);
        CollectionUpdateArgs collUpdateArgs{preImageDoc};
        collUpdateArgs.criteria = BSON("_id" << id);
        collUpdateArgs.update = BSON("$set" << BSON("x" << id));
        collUpdateArgs.updatedDoc = BSON("_id" << id << "x" << id);
        collUpdateArgs.source = OperationSource::kStandard;
        collUpdateArgs.changeStreamPreAndPostImagesEnabledForCollection = true;
        auto args = OplogUpdateEntryArgs(&collUpdateArgs, coll);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(opCtx, args);
    };

    {
        AutoGetCollection autoColl(opCtx, preImageNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        ASSERT(BatchedWriteContext::get(opCtx).writesAreBatched());

        batchUpdate(opCtx, *autoColl, 0);
        batchUpdate(opCtx, *autoColl, 1);
        wuow.commit();
    }

    auto oplogEntry = assertGet(OplogEntry::parse(getSingleOplogEntry(opCtx)));
    ASSERT(oplogEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);

    // The inner operations must carry the tenant id, otherwise this test would not exercise the
    // removed invariant.
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(oplogEntry, oplogEntry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2u);
    for (const auto& innerEntry : innerEntries) {
        ASSERT_TRUE(innerEntry.getTid().has_value());
        ASSERT_EQ(*innerEntry.getTid(), tenantId);
    }

    // Both pre-images must be recorded in the shared pre-images collection.
    for (int id = 0; id < 2; ++id) {
        BSONObj container;
        ChangeStreamPreImageId preImageId{preImageUuid, oplogEntry.getOpTime().getTimestamp(), id};
        auto preImage = getChangeStreamPreImage(opCtx, preImageId, &container);
        ASSERT_BSONOBJ_EQ(preImage.getPreImage(), BSON("_id" << id << "x" << 0));
    }
}

TEST_F(BatchedWriteOutputsTest, CheckHashExistsOnBatchedInsertWithFlagAndRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << "y");
    const CollectionHash expectedHash1 = repl::computeDocValidationHash(doc1);
    const CollectionHash expectedHash2 = repl::computeDocValidationHash(doc2);

    const auto sizeMetadata =
        batchedInsertAndGetSizeMetadata(opCtx, rridNss, doc1, doc2, {RecordId(1), RecordId(2)});
    ASSERT(sizeMetadata.first);
    ASSERT(sizeMetadata.first->getH());
    EXPECT_EQ(*sizeMetadata.first->getH(), expectedHash1);
    EXPECT_FALSE(sizeMetadata.first->getSz().has_value());
    ASSERT(sizeMetadata.second);
    ASSERT(sizeMetadata.second->getH());
    EXPECT_EQ(*sizeMetadata.second->getH(), expectedHash2);
    EXPECT_FALSE(sizeMetadata.second->getSz().has_value());
    EXPECT_NE(*sizeMetadata.first->getH(), *sizeMetadata.second->getH());
}

TEST_F(BatchedWriteOutputsTest, CheckHashDoesNotExistOnBatchedInsertWithoutFlag) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << "y");
    const auto sizeMetadata =
        batchedInsertAndGetSizeMetadata(opCtx, rridNss, doc1, doc2, {RecordId(1), RecordId(2)});
    EXPECT_FALSE(sizeMetadata.first.has_value());
    EXPECT_FALSE(sizeMetadata.second.has_value());
}

TEST_F(BatchedWriteOutputsTest, CheckHashDoesNotExistOnBatchedInsertWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << "y");
    const auto sizeMetadata = batchedInsertAndGetSizeMetadata(opCtx, _nss, doc1, doc2, {});
    EXPECT_FALSE(sizeMetadata.first.has_value());
    EXPECT_FALSE(sizeMetadata.second.has_value());
}

TEST_F(BatchedWriteOutputsTest, CheckHashExistsOnBatchedUpdateWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj preImageDoc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj updatedDoc1 = BSON("_id" << 0 << "data" << "y");
    const BSONObj preImageDoc2 = BSON("_id" << 1 << "data" << 1);
    const BSONObj updatedDoc2 = BSON("_id" << 1 << "data" << 2);
    const CollectionHash expectedHash1 =
        repl::computeUpdateValidationHash(preImageDoc1, updatedDoc1);
    const CollectionHash expectedHash2 =
        repl::computeUpdateValidationHash(preImageDoc2, updatedDoc2);
    const auto sizeMetadata = batchedUpdateAndGetSizeMetadata(opCtx,
                                                              rridNss,
                                                              preImageDoc1,
                                                              updatedDoc1,
                                                              preImageDoc2,
                                                              updatedDoc2,
                                                              RecordId(1),
                                                              RecordId(2));
    ASSERT(sizeMetadata.first);
    ASSERT(sizeMetadata.first->getH());
    EXPECT_EQ(*sizeMetadata.first->getH(), expectedHash1);
    EXPECT_FALSE(sizeMetadata.first->getSz().has_value());
    ASSERT(sizeMetadata.second);
    ASSERT(sizeMetadata.second->getH());
    EXPECT_EQ(*sizeMetadata.second->getH(), expectedHash2);
    EXPECT_FALSE(sizeMetadata.second->getSz().has_value());
    EXPECT_NE(*sizeMetadata.first->getH(), *sizeMetadata.second->getH());
}

TEST_F(BatchedWriteOutputsTest, CheckHashDoesNotExistOnBatchedUpdateWithoutFlag) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << 1);
    const auto sizeMetadata = batchedUpdateAndGetSizeMetadata(
        opCtx, rridNss, doc1, doc1, doc2, doc2, RecordId(1), RecordId(2));
    EXPECT_FALSE(sizeMetadata.first.has_value());
    EXPECT_FALSE(sizeMetadata.second.has_value());
}

TEST_F(BatchedWriteOutputsTest, CheckHashDoesNotExistOnBatchedUpdateWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << 1);
    const auto sizeMetadata = batchedUpdateAndGetSizeMetadata(
        opCtx, _nss, doc1, doc1, doc2, doc2, RecordId(), RecordId());
    EXPECT_FALSE(sizeMetadata.first.has_value());
    EXPECT_FALSE(sizeMetadata.second.has_value());
}

TEST_F(BatchedWriteOutputsTest, CheckHashExistsOnBatchedDeleteWithFlagAndRecordId) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};

    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << "y");
    const CollectionHash expectedHash1 = repl::computeDocValidationHash(doc1);
    const CollectionHash expectedHash2 = repl::computeDocValidationHash(doc2);

    const auto sizeMetadata =
        batchedDeleteAndGetSizeMetadata(opCtx, rridNss, doc1, doc2, RecordId(1), RecordId(2));
    ASSERT(sizeMetadata.first);
    ASSERT(sizeMetadata.first->getH());
    EXPECT_EQ(*sizeMetadata.first->getH(), expectedHash1);
    EXPECT_FALSE(sizeMetadata.first->getSz().has_value());
    ASSERT(sizeMetadata.second);
    ASSERT(sizeMetadata.second->getH());
    EXPECT_EQ(*sizeMetadata.second->getH(), expectedHash2);
    EXPECT_FALSE(sizeMetadata.second->getSz().has_value());
    EXPECT_NE(*sizeMetadata.first->getH(), *sizeMetadata.second->getH());
}

TEST_F(BatchedWriteOutputsTest, CheckHashDoesNotExistOnBatchedDeleteWithoutFlag) {
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << "y");
    const auto sizeMetadata =
        batchedDeleteAndGetSizeMetadata(opCtx, rridNss, doc1, doc2, RecordId(1), RecordId(2));
    EXPECT_FALSE(sizeMetadata.first.has_value());
    EXPECT_FALSE(sizeMetadata.second.has_value());
}

TEST_F(BatchedWriteOutputsTest, CheckHashDoesNotExistOnBatchedDeleteWithoutReplicatedRecordIds) {
    unittest::ServerParameterGuard continuousInternodeScope{
        "featureFlagContinuousInternodeValidationPerDocument", true};
    auto opCtxRaii = cc().makeOperationContext();
    OperationContext* opCtx = opCtxRaii.get();
    const BSONObj doc1 = BSON("_id" << 0 << "data" << "x");
    const BSONObj doc2 = BSON("_id" << 1 << "data" << "y");
    const auto sizeMetadata =
        batchedDeleteAndGetSizeMetadata(opCtx, _nss, doc1, doc2, RecordId(), RecordId());
    EXPECT_FALSE(sizeMetadata.first.has_value());
    EXPECT_FALSE(sizeMetadata.second.has_value());
}

class OnDeleteOutputsTest : public OpObserverTest {

protected:
    void setUp() override {
        OpObserverTest::setUp();
        auto opCtx = cc().makeOperationContext();
        reset(opCtx.get(), _nss, _uuid);
    }

    void logTestCase(const DeleteTestCase& testCase) {
        LOGV2(5739905,
              "DeleteTestCase",
              "ChangeStreamPreAndPostImagesEnabled"_attr = testCase.changeStreamImagesEnabled,
              "RetryableFindAndModifyLocation"_attr =
                  testCase.getRetryableFindAndModifyLocationStr(),
              "OplogGrouping"_attr = testCase.oplogGroupType == kGroup,
              "ExpectedOplogEntries"_attr = testCase.numOutputOplogs);
    }

    void initializeOplogDeleteEntryArgs(OperationContext* opCtx,
                                        const DeleteTestCase& testCase,
                                        OplogDeleteEntryArgs* deleteArgs) {
        deleteArgs->changeStreamPreAndPostImagesEnabledForCollection =
            testCase.changeStreamImagesEnabled;

        switch (testCase.retryableOptions) {
            case kNotRetryable:
                deleteArgs->retryableFindAndModifyLocation = kNotRetryable;
                break;
            case kRecordInSideCollection:
                deleteArgs->retryableFindAndModifyLocation = kRecordInSideCollection;
                break;
        }
    }

    void checkSideCollectionIfNeeded(
        OperationContext* opCtx,
        const DeleteTestCase& testCase,
        const OplogDeleteEntryArgs& deleteArgs,
        const std::vector<BSONObj>& oplogs,
        const OplogEntry& deleteOplogEntry,
        const boost::optional<OplogEntry> applyOpsOplogEntry = boost::none) {
        bool didWriteInSideCollection =
            deleteArgs.retryableFindAndModifyLocation == kRecordInSideCollection;
        if (didWriteInSideCollection) {
            repl::ImageEntry imageEntry =
                getImageEntryFromSideCollection(opCtx, *deleteOplogEntry.getSessionId());
            ASSERT(imageEntry.getImageKind() == deleteOplogEntry.getNeedsRetryImage());
            if (applyOpsOplogEntry) {
                ASSERT_FALSE(applyOpsOplogEntry->getNeedsRetryImage());
            }
            ASSERT(imageEntry.getImageKind() == repl::RetryImageEnum::kPreImage);
            ASSERT_BSONOBJ_EQ(_deletedDoc, imageEntry.getImage());

            // If 'deleteOplogEntry' has opTime T, opTime T-1 must be reserved for potential
            // forged noop oplog entry for the preImage written to the side collection.
            const Timestamp forgeNoopTimestamp = deleteOplogEntry.getTimestamp() - 1;
            ASSERT_FALSE(findByTimestamp(oplogs, forgeNoopTimestamp));
        } else {
            ASSERT_FALSE(deleteOplogEntry.getNeedsRetryImage());
            if (deleteOplogEntry.getSessionId()) {
                ASSERT_FALSE(
                    didWriteImageEntryToSideCollection(opCtx, *deleteOplogEntry.getSessionId()));
            } else {
                // Session id is missing only for non-retryable option.
                ASSERT(testCase.retryableOptions == kNotRetryable);
            }
        }
    }

    void checkChangeStreamImagesIfNeeded(OperationContext* opCtx,
                                         const DeleteTestCase& testCase,
                                         const OplogDeleteEntryArgs& deleteArgs,
                                         const OplogEntry& deleteOplogEntry) {
        const Timestamp preImageOpTime = deleteOplogEntry.getOpTime().getTimestamp();
        ChangeStreamPreImageId preImageId(_uuid, preImageOpTime, 0);
        if (deleteArgs.changeStreamPreAndPostImagesEnabledForCollection) {
            BSONObj container;
            ChangeStreamPreImage preImage = getChangeStreamPreImage(opCtx, preImageId, &container);
            ASSERT_BSONOBJ_EQ(_deletedDoc, preImage.getPreImage());
            ASSERT_EQ(deleteOplogEntry.getWallClockTime(), preImage.getOperationTime());
        }
    }

    std::vector<DeleteTestCase> _cases{
        {kChangeStreamImagesDisabled, kNotRetryable, noGroup, 1},
        {kChangeStreamImagesDisabled, kNotRetryable, kGroup, 1},
        {kChangeStreamImagesDisabled, kRecordInSideCollection, noGroup, 1},
        {kChangeStreamImagesEnabled, kNotRetryable, noGroup, 1},
        {kChangeStreamImagesEnabled, kNotRetryable, kGroup, 1},
        {kChangeStreamImagesEnabled, kRecordInSideCollection, noGroup, 1},
    };

    const NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    const UUID _uuid = UUID::gen();
    const BSONObj _deletedDoc = BSON("_id" << 0 << "valuePriorToDelete"
                                           << "marvelous");
};

TEST_F(OnDeleteOutputsTest, TestNonTransactionFundamentalOnDeleteOutputs) {
    // Register the OpObserverImpl, FindAndModifyImagesOpObserver, and
    // ChangeStreamPreImagesOpObserver to the registry.
    // These OpObservers work together to ensure that images for retryable findAndModify and
    // change streams are written correctly to the respective side collections.
    // It falls into cases where `ReservedTimes` is expected to be instantiated. Due to strong
    // encapsulation, we use the registry that managers the `ReservedTimes` on our behalf.
    auto opObserver = opObserverRegistry();
    opObserver->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver->addObserver(std::make_unique<FindAndModifyImagesOpObserver>());
    opObserver->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    for (std::size_t testIdx = 0; testIdx < _cases.size(); ++testIdx) {
        const auto& testCase = _cases[testIdx];
        logTestCase(testCase);

        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();

        // Phase 1: Clearing any state and setting up fixtures/the delete call.
        resetOplogAndTransactions(opCtx);

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        if (testCase.isRetryable()) {
            beginRetryableWriteWithTxnNumber(opCtx, testIdx, contextSession);
        }

        // Phase 2: Call the code we're testing.
        OplogDeleteEntryArgs deleteEntryArgs;
        initializeOplogDeleteEntryArgs(opCtx, testCase, &deleteEntryArgs);

        WriteUnitOfWork wuow(opCtx, testCase.oplogGroupType);
        AutoGetCollection locks(opCtx, _nss, MODE_IX);
        const auto& documentKey = getDocumentKey(*locks, _deletedDoc);
        opObserver->onDelete(opCtx,
                             *locks,
                             testCase.isRetryable() ? 1 : kUninitializedStmtId,
                             _deletedDoc,
                             documentKey,
                             deleteEntryArgs);
        wuow.commit();

        // Phase 3: Analyze the results:
        // This `getNOplogEntries` also asserts that all oplogs are retrieved.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, testCase.numOutputOplogs);
        // Entries are returned in ascending timestamp order.
        auto deleteOplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
        checkSideCollectionIfNeeded(opCtx, testCase, deleteEntryArgs, oplogs, deleteOplogEntry);
        checkChangeStreamImagesIfNeeded(opCtx, testCase, deleteEntryArgs, deleteOplogEntry);
        ASSERT(!deleteOplogEntry.getIsTimeseries());
    }
}

TEST_F(OnDeleteOutputsTest, TestTransactionFundamentalOnDeleteOutputs) {
    // Register the OpObserverImpl, FindAndModifyImagesOpObserver, and
    // ChangeStreamPreImagesOpObserver to registry.
    // These OpObservers work together to ensure that images for retryable findAndModify and
    // change streams are written correctly to the respective side collections.
    // It falls into cases where `ReservedTimes` is expected to be instantiated. Due to strong
    // encapsulation, we use the registry that managers the `ReservedTimes` on our behalf.
    auto opObserver = opObserverRegistry();
    opObserver->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserver->addObserver(std::make_unique<FindAndModifyImagesOpObserver>());
    opObserver->addObserver(std::make_unique<ChangeStreamPreImagesOpObserver>());

    for (std::size_t testIdx = 0; testIdx < _cases.size(); ++testIdx) {
        const auto& testCase = _cases[testIdx];
        if (testCase.oplogGroupType == kGroup) {
            // Transactions cannot use batched writes.
            continue;
        }
        logTestCase(testCase);

        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();

        // Phase 1: Clearing any state and setting up fixtures/the delete call.
        resetOplogAndTransactions(opCtx);

        std::unique_ptr<MongoDSessionCatalog::Session> contextSession;
        if (testCase.isRetryable()) {
            beginRetryableInternalTransactionWithTxnNumber(opCtx, testIdx, contextSession);
        } else {
            beginNonRetryableTransactionWithTxnNumber(opCtx, testIdx, contextSession);
        }

        // Phase 2: Call the code we're testing.
        OplogDeleteEntryArgs deleteEntryArgs;
        initializeOplogDeleteEntryArgs(opCtx, testCase, &deleteEntryArgs);
        const auto stmtId = testCase.isRetryable() ? 1 : kUninitializedStmtId;

        WriteUnitOfWork wuow(opCtx, testCase.oplogGroupType);
        AutoGetCollection locks(opCtx, _nss, MODE_IX);
        const auto& documentKey = getDocumentKey(*locks, _deletedDoc);
        opObserver->onDelete(opCtx, *locks, stmtId, _deletedDoc, documentKey, deleteEntryArgs);
        commitUnpreparedTransaction<OpObserverRegistry>(opCtx, *opObserver);
        wuow.commit();

        // Phase 3: Analyze the results:
        // This `getNOplogEntries` also asserts that all oplogs are retrieved.
        std::vector<BSONObj> oplogs = getNOplogEntries(opCtx, testCase.numOutputOplogs);
        // Entries are returned in ascending timestamp order.
        auto applyOpsOplogEntry = assertGet(OplogEntry::parse(oplogs.back()));
        auto deleteOplogEntry = getInnerEntryFromApplyOpsOplogEntry(applyOpsOplogEntry);
        checkSideCollectionIfNeeded(
            opCtx, testCase, deleteEntryArgs, oplogs, deleteOplogEntry, applyOpsOplogEntry);
        checkChangeStreamImagesIfNeeded(opCtx, testCase, deleteEntryArgs, deleteOplogEntry);
    }
}

class OpObserverMultiEntryTransactionTest : public OpObserverTransactionTest {
    void setUp() override {
        _prevPackingLimit = gMaxNumberOfTransactionOperationsInSingleOplogEntry;
        gMaxNumberOfTransactionOperationsInSingleOplogEntry = 1;
        OpObserverTransactionTest::setUp();
    }

    void tearDown() override {
        OpObserverTransactionTest::tearDown();
        gMaxNumberOfTransactionOperationsInSingleOplogEntry = _prevPackingLimit;
    }

private:
    int _prevPackingLimit;
};

// Parameterized variant of OpObserverMultiEntryTransactionTest that runs the multi-entry
// transactional op-observer tests with the 'allowEndOfTransaction' server parameter both enabled
// and disabled. The 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag is enabled
// throughout, because the write path requires it in addition to the parameter.
class OpObserverMultiEntryTransactionEndOfTransactionTest
    : public OpObserverMultiEntryTransactionTest,
      public testing::WithParamInterface<bool> {
private:
    // The write path requires the feature flag in addition to the parameter, so it is enabled for
    // the whole test while the parameter is varied.
    unittest::ServerParameterGuard _featureFlagGuard{
        "featureFlagEndOfTransactionChangeEventSynthesis", true};
};

TEST_P(OpObserverMultiEntryTransactionEndOfTransactionTest, TransactionSingleStatementTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");
    std::vector<InsertStatement> inserts;
    inserts.emplace_back(0, BSON("_id" << 0 << "a" << std::string(BSONObjMaxUserSize, 'a')));

    AutoGetCollection autoColl(opCtx(), nss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    opObserver().onInserts(opCtx(),
                           *autoColl,
                           inserts.begin(),
                           inserts.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts.size(), false),
                           /*defaultFromMigrate=*/false);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObj = getNOplogEntries(opCtx(), 1)[0];
    checkSessionAndTransactionFields(oplogEntryObj);
    auto oplogEntry = assertGet(OplogEntry::parse(oplogEntryObj));
    ASSERT(!oplogEntry.shouldPrepare());
    ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
    ASSERT_EQ(repl::OpTime(), *oplogEntry.getPrevWriteOpTimeInTransaction());

    // The implicit commit oplog entry.
    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "i"
                           << "ns" << nss.toString_forTest() << "ui" << uuid << "o"
                           << BSON("_id" << 0 << "a" << std::string(BSONObjMaxUserSize, 'a'))
                           << "o2" << BSON("_id" << 0))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), oplogEntry.getObject());
}

TEST_P(OpObserverMultiEntryTransactionEndOfTransactionTest, TransactionalInsertTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");
    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0, BSON("_id" << 0));
    inserts1.emplace_back(1, BSON("_id" << 1));
    std::vector<InsertStatement> inserts2;
    inserts2.emplace_back(0, BSON("_id" << 2));
    inserts2.emplace_back(1, BSON("_id" << 3));
    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);
    opObserver().onInserts(opCtx(),
                           *autoColl2,
                           inserts2.begin(),
                           inserts2.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts2.size(), false),
                           /*defaultFromMigrate=*/false);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 4);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT(!oplogEntry.shouldPrepare());
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }
    auto oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                           << "o" << BSON("_id" << 0) << "o2" << BSON("_id" << 0)))
                   << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                           << "o" << BSON("_id" << 1) << "o2" << BSON("_id" << 1)))
                   << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[1].getObject());

    oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                           << "o" << BSON("_id" << 2) << "o2" << BSON("_id" << 2)))
                   << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[2].getObject());

    // This should be the implicit commit oplog entry, indicated by the absence of the
    // 'partialTxn' field.
    oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                           << "o" << BSON("_id" << 3) << "o2" << BSON("_id" << 3)))
                   << "count" << 4);
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), oplogEntries[3].getObject());
}

TEST_P(OpObserverMultiEntryTransactionEndOfTransactionTest, TransactionalUpdateTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "update");

    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);

    const auto criteria1 = BSON("_id" << 0);
    const auto preImageDoc1 = criteria1;
    CollectionUpdateArgs updateArgs1{preImageDoc1};
    updateArgs1.criteria = criteria1;
    updateArgs1.stmtIds = {0};
    updateArgs1.updatedDoc = BSON("_id" << 0 << "data"
                                        << "x");
    updateArgs1.update = BSON("$set" << BSON("data" << "x"));
    OplogUpdateEntryArgs update1(&updateArgs1, *autoColl1);

    const auto criteria2 = BSON("_id" << 1);
    const auto preImageDoc2 = criteria2;
    CollectionUpdateArgs updateArgs2{preImageDoc2};
    updateArgs2.criteria = criteria2;
    updateArgs2.stmtIds = {1};
    updateArgs2.updatedDoc = BSON("_id" << 1 << "data"
                                        << "y");
    updateArgs2.update = BSON("$set" << BSON("data" << "y"));
    OplogUpdateEntryArgs update2(&updateArgs2, *autoColl2);

    opObserver().onUpdate(opCtx(), update1);
    opObserver().onUpdate(opCtx(), update2);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT(!oplogEntry.shouldPrepare());
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "u"
                                                << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                                << "o" << BSON("$set" << BSON("data" << "x"))
                                                << "o2" << BSON("_id" << 0)))
                        << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    // This should be the implicit commit oplog entry, indicated by the absence of the
    // 'partialTxn' field.
    oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "u"
                                                << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                                << "o" << BSON("$set" << BSON("data" << "y"))
                                                << "o2" << BSON("_id" << 1)))
                        << "count" << 2);
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), oplogEntries[1].getObject());
}

TEST_P(OpObserverMultiEntryTransactionEndOfTransactionTest, TransactionalDeleteTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "delete");

    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    OplogDeleteEntryArgs args;

    auto doc1 = BSON("_id" << 0 << "data"
                           << "x");
    const auto& documentKeyX = getDocumentKey(*autoColl1, doc1);
    opObserver().onDelete(opCtx(), *autoColl1, 0, doc1, documentKeyX, args);

    auto doc2 = BSON("_id" << 1 << "data"
                           << "y");
    const auto& documentKeyY = getDocumentKey(*autoColl2, doc2);
    opObserver().onDelete(opCtx(), *autoColl2, 0, doc2, documentKeyY, args);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT(!oplogEntry.shouldPrepare());
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "d"
                                                << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                                << "o" << BSON("_id" << 0)))
                        << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    // This should be the implicit commit oplog entry, indicated by the absence of the
    // 'partialTxn' field.
    oExpected = oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "d"
                                                << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                                << "o" << BSON("_id" << 1)))
                        << "count" << 2);
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), oplogEntries[1].getObject());
}

TEST_F(OpObserverMultiEntryTransactionTest, TransactionalInsertPrepareTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0, BSON("_id" << 0));
    inserts1.emplace_back(1, BSON("_id" << 1));
    std::vector<InsertStatement> inserts2;
    inserts2.emplace_back(0, BSON("_id" << 2));
    inserts2.emplace_back(1, BSON("_id" << 3));

    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);
    opObserver().onInserts(opCtx(),
                           *autoColl2,
                           inserts2.begin(),
                           inserts2.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts2.size(), false),
                           /*defaultFromMigrate=*/false);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());
    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 4);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }

    auto oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                           << "o" << BSON("_id" << 0) << "o2" << BSON("_id" << 0)))
                   << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                           << "o" << BSON("_id" << 1) << "o2" << BSON("_id" << 1)))
                   << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[1].getObject());

    oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                           << "o" << BSON("_id" << 2) << "o2" << BSON("_id" << 2)))
                   << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[2].getObject());

    oExpected = BSON(
        "applyOps" << BSON_ARRAY(BSON("op" << "i"
                                           << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                           << "o" << BSON("_id" << 3) << "o2" << BSON("_id" << 3)))
                   << "prepare" << true << "count" << 4 << "startOpTime"
                   << oplogEntries[0].getOpTime().toBSON());
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[3].getObject());

    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverMultiEntryTransactionTest, TransactionalUpdatePrepareTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "update");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);

    const auto criteria1 = BSON("_id" << 0);
    const auto preImageDoc1 = criteria1;
    CollectionUpdateArgs updateArgs1{preImageDoc1};
    updateArgs1.criteria = criteria1;
    updateArgs1.stmtIds = {0};
    updateArgs1.updatedDoc = BSON("_id" << 0 << "data"
                                        << "x");
    updateArgs1.update = BSON("$set" << BSON("data" << "x"));
    OplogUpdateEntryArgs update1(&updateArgs1, *autoColl1);

    const auto criteria2 = BSON("_id" << 1);
    const auto preImageDoc2 = criteria2;
    CollectionUpdateArgs updateArgs2{preImageDoc2};
    updateArgs2.criteria = criteria2;
    updateArgs2.stmtIds = {1};
    updateArgs2.updatedDoc = BSON("_id" << 1 << "data"
                                        << "y");
    updateArgs2.update = BSON("$set" << BSON("data" << "y"));
    OplogUpdateEntryArgs update2(&updateArgs2, *autoColl2);

    opObserver().onUpdate(opCtx(), update1);
    opObserver().onUpdate(opCtx(), update2);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());
    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "u"
                                                << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                                << "o" << BSON("$set" << BSON("data" << "x"))
                                                << "o2" << BSON("_id" << 0)))
                        << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "u"
                                                << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                                << "o" << BSON("$set" << BSON("data" << "y"))
                                                << "o2" << BSON("_id" << 1)))
                        << "prepare" << true << "count" << 2 << "startOpTime"
                        << oplogEntries[0].getOpTime().toBSON());
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[1].getObject());

    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverMultiEntryTransactionTest, TransactionalDeletePrepareTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "delete");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    OplogDeleteEntryArgs args;

    auto doc1 = BSON("_id" << 0 << "data"
                           << "x");
    const auto& documentKeyX = getDocumentKey(*autoColl1, doc1);
    opObserver().onDelete(opCtx(), *autoColl1, 0, doc1, documentKeyX, args);

    auto doc2 = BSON("_id" << 1 << "data"
                           << "y");
    const auto& documentKeyY = getDocumentKey(*autoColl2, doc2);
    opObserver().onDelete(opCtx(), *autoColl2, 0, doc2, documentKeyY, args);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    ASSERT_EQ(prepareOpTime.getTimestamp(),
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());
    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(BSON("op" << "d"
                                                << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                                << "o" << BSON("_id" << 0)))
                        << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    oExpected = BSON("applyOps" << BSON_ARRAY(BSON("op" << "d"
                                                        << "ns" << nss2.toString_forTest() << "ui"
                                                        << uuid2 << "o" << BSON("_id" << 1)))
                                << "prepare" << true << "count" << 2 << "startOpTime"
                                << oplogEntries[0].getOpTime().toBSON());
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[1].getObject());

    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverMultiEntryTransactionTest, CommitPreparedTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));
    inserts1.emplace_back(1,
                          BSON("_id" << 1 << "data"
                                     << "y"));

    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 2);

    const auto insertEntry = assertGet(OplogEntry::parse(oplogEntryObjs[0]));
    ASSERT_TRUE(insertEntry.getOpType() == repl::OpTypeEnum::kCommand);
    ASSERT_TRUE(insertEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);

    // This should be the implicit prepare entry.
    const auto prepareEntry = assertGet(OplogEntry::parse(oplogEntryObjs[1]));
    ASSERT_TRUE(prepareEntry.getOpType() == repl::OpTypeEnum::kCommand);
    ASSERT_TRUE(prepareEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT_EQ(prepareEntry.getObject()["prepare"].boolean(), true);

    const auto startOpTime = insertEntry.getOpTime();

    txnParticipant.unstashTransactionResources(opCtx(), "commitTransaction");
    const auto prepareTimestamp = prepareOpTime.getTimestamp();
    ASSERT_EQ(prepareTimestamp,
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());

    // Reserve oplog entry for the commit oplog entry.
    OplogSlot commitSlot = reserveOpTimeInSideTransaction(opCtx());

    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());
    txnParticipant.stashTransactionResources(opCtx());
    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    assertTxnRecordStartOpTime(startOpTime);
    txnParticipant.unstashTransactionResources(opCtx(), "commitTransaction");

    // Mimic committing the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();

    // commitTimestamp must be greater than the prepareTimestamp.
    auto commitTimestamp = Timestamp(prepareTimestamp.getSecs(), prepareTimestamp.getInc() + 1);

    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, commitTimestamp);
    }
    oplogEntryObjs = getNOplogEntries(opCtx(), 3);
    const auto commitOplogObj = oplogEntryObjs.back();
    checkSessionAndTransactionFields(commitOplogObj);
    auto commitEntry = assertGet(OplogEntry::parse(commitOplogObj));
    auto o = commitEntry.getObject();
    auto oExpected = BSON("commitTransaction" << 1 << "commitTimestamp" << commitTimestamp);
    ASSERT_BSONOBJ_EQ(oExpected, o);
    ASSERT_TRUE(commitEntry.getPrevWriteOpTimeInTransaction());
    ASSERT_EQ(*commitEntry.getPrevWriteOpTimeInTransaction(), prepareEntry.getOpTime());

    assertTxnRecord(txnNum(), commitSlot, DurableTxnStateEnum::kCommitted);
    // startTimestamp should no longer be set once the transaction has been committed.
    assertTxnRecordStartOpTime(boost::none);
}

TEST_F(OpObserverMultiEntryTransactionTest, AbortPreparedTest) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));

    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 1);

    const auto insertEntry = assertGet(OplogEntry::parse(oplogEntryObjs[0]));
    ASSERT_TRUE(insertEntry.getOpType() == repl::OpTypeEnum::kCommand);
    ASSERT_TRUE(insertEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);
    const auto startOpTime = insertEntry.getOpTime();

    const auto prepareTimestamp = prepareOpTime.getTimestamp();

    const auto prepareEntry = insertEntry;
    ASSERT_EQ(prepareEntry.getObject()["prepare"].boolean(), true);

    // Reserve oplog entry for the abort oplog entry.
    OplogSlot abortSlot = reserveOpTimeInSideTransaction(opCtx());

    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());
    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    assertTxnRecordStartOpTime(startOpTime);
    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
    ASSERT_EQ(prepareTimestamp,
              shard_role_details::getRecoveryUnit(opCtx())->getPrepareTimestamp());

    // Mimic aborting the transaction by resetting the WUOW.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();
    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onTransactionAbort(opCtx(), abortSlot);
    }
    txnParticipant.transitionToAbortedWithPrepareforTest(opCtx());

    txnParticipant.stashTransactionResources(opCtx());
    oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    auto abortOplogObj = oplogEntryObjs.back();
    checkSessionAndTransactionFields(abortOplogObj);
    auto abortEntry = assertGet(OplogEntry::parse(abortOplogObj));
    auto o = abortEntry.getObject();
    auto oExpected = BSON("abortTransaction" << 1);
    ASSERT_BSONOBJ_EQ(oExpected, o);
    ASSERT_TRUE(abortEntry.getPrevWriteOpTimeInTransaction());
    ASSERT_EQ(*abortEntry.getPrevWriteOpTimeInTransaction(), prepareEntry.getOpTime());

    assertTxnRecord(txnNum(), abortSlot, DurableTxnStateEnum::kAborted);
    // startOpTime should no longer be set once a transaction has been aborted.
    assertTxnRecordStartOpTime(boost::none);
}

TEST_P(OpObserverMultiEntryTransactionEndOfTransactionTest, UnpreparedTransactionPackingTest) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    gMaxNumberOfTransactionOperationsInSingleOplogEntry = std::numeric_limits<int>::max();

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");
    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0, BSON("_id" << 0));
    inserts1.emplace_back(1, BSON("_id" << 1));
    std::vector<InsertStatement> inserts2;
    inserts2.emplace_back(0, BSON("_id" << 2));
    inserts2.emplace_back(1, BSON("_id" << 3));
    WriteUnitOfWork wuow(opCtx());
    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);
    opObserver().onInserts(opCtx(),
                           *autoColl2,
                           inserts2.begin(),
                           inserts2.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts2.size(), false),
                           /*defaultFromMigrate=*/false);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 1);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT(!oplogEntry.shouldPrepare());
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }
    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                 BSON("op" << "i"
                           << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                           << BSON("_id" << 0) << "o2" << BSON("_id" << 0))
                 << BSON("op" << "i"
                              << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                              << BSON("_id" << 1) << "o2" << BSON("_id" << 1))
                 << BSON("op" << "i"
                              << "ns" << nss2.toString_forTest() << "ui" << uuid2 << "o"
                              << BSON("_id" << 2) << "o2" << BSON("_id" << 2))
                 << BSON("op" << "i"
                              << "ns" << nss2.toString_forTest() << "ui" << uuid2 << "o"
                              << BSON("_id" << 3) << "o2" << BSON("_id" << 3))));
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), oplogEntries[0].getObject());
}

TEST_P(OpObserverMultiEntryTransactionEndOfTransactionTest,
       CommitPreparedTransactionWritesEndOfTransactionMarker) {
    // A replica-set prepared transaction commits through a standalone 'commitTransaction' entry
    // rather than an applyOps entry, and has no coordinator-supplied accounting metadata. The write
    // path records the 'allowEndOfTransaction' marker on that entry's 'o2' (never on its strictly
    // parsed 'o') only while the parameter is enabled, so a change stream can synthesize an
    // end-of-transaction event for the transaction.
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));
    inserts1.emplace_back(1,
                          BSON("_id" << 1 << "data"
                                     << "y"));

    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);

    auto reservedSlots = prepareTransaction();
    auto prepareTimestamp = reservedSlots.back().getTimestamp();

    txnParticipant.stashTransactionResources(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "commitTransaction");

    // Reserve the oplog entry for the commit oplog entry.
    OplogSlot commitSlot = reserveOpTimeInSideTransaction(opCtx());

    // Mimic committing the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();

    // commitTimestamp must be greater than the prepareTimestamp.
    auto commitTimestamp = Timestamp(prepareTimestamp.getSecs(), prepareTimestamp.getInc() + 1);

    {
        Lock::GlobalLock lk(opCtx(), MODE_IX);
        opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, commitTimestamp);
    }

    // The oplog holds the insert, the implicit prepare entry, and the commit entry.
    auto commitOplogObj = getNOplogEntries(opCtx(), 3).back();
    checkSessionAndTransactionFields(commitOplogObj);
    auto commitEntry = assertGet(OplogEntry::parse(commitOplogObj));

    // The marker is never written on the commit entry's 'o', so that older binaries that parse 'o'
    // strictly do not reject the entry.
    auto oExpected = BSON("commitTransaction" << 1 << "commitTimestamp" << commitTimestamp);
    ASSERT_BSONOBJ_EQ(oExpected, commitEntry.getObject());

    // The marker is written on the commit entry's 'o2' only while the parameter is enabled.
    if (GetParam()) {
        ASSERT_TRUE(commitEntry.getObject2().has_value());
        ASSERT_BSONOBJ_EQ(BSON("allowEndOfTransaction" << true), *commitEntry.getObject2());
    } else {
        ASSERT_FALSE(commitEntry.getObject2().has_value());
    }
}

INSTANTIATE_TEST_SUITE_P(AllowEndOfTransaction,
                         OpObserverMultiEntryTransactionEndOfTransactionTest,
                         testing::Bool());

TEST_F(OpObserverMultiEntryTransactionTest, PreparedTransactionPackingTest) {
    gMaxNumberOfTransactionOperationsInSingleOplogEntry = std::numeric_limits<int>::max();

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");
    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0, BSON("_id" << 0));
    inserts1.emplace_back(1, BSON("_id" << 1));
    std::vector<InsertStatement> inserts2;
    inserts2.emplace_back(0, BSON("_id" << 2));
    inserts2.emplace_back(1, BSON("_id" << 3));

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);
    AutoGetCollection autoColl2(opCtx(), nss2, MODE_IX);
    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);
    opObserver().onInserts(opCtx(),
                           *autoColl2,
                           inserts2.begin(),
                           inserts2.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts2.size(), false),
                           /*defaultFromMigrate=*/false);

    auto reservedSlots = prepareTransaction();

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObj = getSingleOplogEntry(opCtx());
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    checkSessionAndTransactionFields(oplogEntryObj);
    oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
    const auto& oplogEntry = oplogEntries.back();
    ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
    ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
    ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
    expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};

    auto oExpected =
        BSON("applyOps" << BSON_ARRAY(
                               BSON("op" << "i"
                                         << "ns" << nss1.toString_forTest() << "ui" << uuid1 << "o"
                                         << BSON("_id" << 0) << "o2" << BSON("_id" << 0))
                               << BSON("op" << "i"
                                            << "ns" << nss1.toString_forTest() << "ui" << uuid1
                                            << "o" << BSON("_id" << 1) << "o2" << BSON("_id" << 1))
                               << BSON("op" << "i"
                                            << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                            << "o" << BSON("_id" << 2) << "o2" << BSON("_id" << 2))
                               << BSON("op" << "i"
                                            << "ns" << nss2.toString_forTest() << "ui" << uuid2
                                            << "o" << BSON("_id" << 3) << "o2" << BSON("_id" << 3)))
                        << "prepare" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    txnParticipant.unstashTransactionResources(opCtx(), "abortTransaction");
}

TEST_F(OpObserverMultiEntryTransactionTest, CommitPreparedPackingTest) {
    gMaxNumberOfTransactionOperationsInSingleOplogEntry = std::numeric_limits<int>::max();
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    AutoGetCollection autoColl1(opCtx(), nss1, MODE_IX);

    std::vector<InsertStatement> inserts1;
    inserts1.emplace_back(0,
                          BSON("_id" << 0 << "data"
                                     << "x"));
    inserts1.emplace_back(1,
                          BSON("_id" << 1 << "data"
                                     << "y"));

    opObserver().onInserts(opCtx(),
                           *autoColl1,
                           inserts1.begin(),
                           inserts1.end(),
                           /*recordIds=*/{},
                           /*fromMigrate=*/std::vector<bool>(inserts1.size(), false),
                           /*defaultFromMigrate=*/false);

    auto reservedSlots = prepareTransaction();
    auto prepareOpTime = reservedSlots.back();

    txnParticipant.stashTransactionResources(opCtx());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 1);

    // This should be the implicit prepare oplog entry.
    const auto insertEntry = assertGet(OplogEntry::parse(oplogEntryObjs[0]));
    ASSERT_TRUE(insertEntry.getOpType() == repl::OpTypeEnum::kCommand);
    ASSERT_TRUE(insertEntry.getCommandType() == OplogEntry::CommandType::kApplyOps);
    ASSERT_EQ(insertEntry.getObject()["prepare"].boolean(), true);

    // If we are only going to write a single prepare oplog entry, but we have reserved multiple
    // oplog slots, at T=1 and T=2, for example, then the 'prepare' oplog entry should be
    // written at T=2 i.e. the last reserved slot.  In this case, the 'startOpTime' of the
    // transaction should also be set to T=2, not T=1. We verify that below.
    const auto startOpTime = prepareOpTime;

    const auto prepareTimestamp = prepareOpTime.getTimestamp();

    // Reserve oplog entry for the commit oplog entry.
    OplogSlot commitSlot = reserveOpTimeInSideTransaction(opCtx());

    ASSERT_EQ(prepareOpTime, txnParticipant.getLastWriteOpTime());
    assertTxnRecord(txnNum(), prepareOpTime, DurableTxnStateEnum::kPrepared);
    assertTxnRecordStartOpTime(startOpTime);
    txnParticipant.unstashTransactionResources(opCtx(), "commitTransaction");

    // Mimic committing the transaction.
    shard_role_details::setWriteUnitOfWork(opCtx(), nullptr);
    shard_role_details::getLocker(opCtx())->unsetMaxLockTimeout();

    // commitTimestamp must be greater than the prepareTimestamp.
    auto commitTimestamp = Timestamp(prepareTimestamp.getSecs(), prepareTimestamp.getInc() + 1);

    opObserver().onPreparedTransactionCommit(opCtx(), commitSlot, commitTimestamp);

    oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    const auto commitOplogObj = oplogEntryObjs.back();
    checkSessionAndTransactionFields(commitOplogObj);
    auto commitEntry = assertGet(OplogEntry::parse(commitOplogObj));
    auto o = commitEntry.getObject();
    auto oExpected = BSON("commitTransaction" << 1 << "commitTimestamp" << commitTimestamp);
    ASSERT_BSONOBJ_EQ(oExpected, o);
    ASSERT_TRUE(commitEntry.getPrevWriteOpTimeInTransaction());
    ASSERT_EQ(*commitEntry.getPrevWriteOpTimeInTransaction(), insertEntry.getOpTime());

    assertTxnRecord(txnNum(), commitSlot, DurableTxnStateEnum::kCommitted);
    // startTimestamp should no longer be set once the transaction has been committed.
    assertTxnRecordStartOpTime(boost::none);
}

/**
 * Test fixture with sessions and an extra-large oplog for testing large transactions.
 */
class OpObserverLargeTransactionTest : public OpObserverTransactionTest {
private:
    repl::ReplSettings createReplSettings() override {
        repl::ReplSettings settings;
        // We need an oplog comfortably large enough to hold an oplog entry that exceeds the
        // BSON size limit.  Otherwise we will get the wrong error code when trying to write
        // one.
        settings.setOplogSizeBytes(BSONObjMaxInternalSize + 2 * 1024 * 1024);
        settings.setReplSetString("mySet/node1:12345");
        return settings;
    }
};

// Parameterized variant of OpObserverLargeTransactionTest that runs the large-transaction test
// with the 'allowEndOfTransaction' server parameter both enabled and disabled. The
// 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag is enabled throughout, because the
// write path requires it in addition to the parameter.
class OpObserverLargeTransactionEndOfTransactionTest : public OpObserverLargeTransactionTest,
                                                       public testing::WithParamInterface<bool> {
private:
    // The write path requires the feature flag in addition to the parameter, so it is enabled for
    // the whole test while the parameter is varied.
    unittest::ServerParameterGuard _featureFlagGuard{
        "featureFlagEndOfTransactionChangeEventSynthesis", true};
};

// Tests that a large transaction may be committed.  This test creates a transaction with two
// operations that together are just big enough to exceed the size limit, which should result in
// a two oplog entry transaction.
TEST_P(OpObserverLargeTransactionEndOfTransactionTest,
       LargeTransactionCreatesMultipleOplogEntries) {
    unittest::ServerParameterGuard allowEndOfTransactionGuard("allowEndOfTransaction", GetParam());

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.unstashTransactionResources(opCtx(), "insert");

    // This size is crafted such that two operations of this size are not too big to fit in a
    // single oplog entry, but two operations plus oplog overhead are too big to fit in a single
    // oplog entry.
    constexpr size_t kHalfTransactionSize = BSONObjMaxInternalSize / 2 - 175;
    std::unique_ptr<uint8_t[]> halfTransactionData(new uint8_t[kHalfTransactionSize]());
    auto operation1 = repl::DurableOplogEntry::makeInsertOperation(
        nss,
        uuid,
        BSON("_id" << 0 << "data"
                   << BSONBinData(halfTransactionData.get(), kHalfTransactionSize, BinDataGeneral)),
        BSON("_id" << 0));
    auto operation2 = repl::DurableOplogEntry::makeInsertOperation(
        nss,
        uuid,
        BSON("_id" << 0 << "data"
                   << BSONBinData(halfTransactionData.get(), kHalfTransactionSize, BinDataGeneral)),
        BSON("_id" << 0));
    txnParticipant.addTransactionOperation(opCtx(), operation1);
    txnParticipant.addTransactionOperation(opCtx(), operation2);
    auto txnOps = txnParticipant.retrieveCompletedTransactionOperations(opCtx());
    ASSERT_EQUALS(txnOps->getNumberOfPrePostImagesToWrite(), 0);
    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());
    auto oplogEntryObjs = getNOplogEntries(opCtx(), 2);
    std::vector<OplogEntry> oplogEntries;
    mongo::repl::OpTime expectedPrevWriteOpTime;
    for (const auto& oplogEntryObj : oplogEntryObjs) {
        checkSessionAndTransactionFields(oplogEntryObj);
        oplogEntries.push_back(assertGet(OplogEntry::parse(oplogEntryObj)));
        const auto& oplogEntry = oplogEntries.back();
        ASSERT(!oplogEntry.shouldPrepare());
        ASSERT_TRUE(oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_EQ(expectedPrevWriteOpTime, *oplogEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_LT(expectedPrevWriteOpTime.getTimestamp(), oplogEntry.getTimestamp());
        expectedPrevWriteOpTime = repl::OpTime{oplogEntry.getTimestamp(), *oplogEntry.getTerm()};
    }

    auto oExpected = BSON("applyOps" << BSON_ARRAY(operation1.toBSON()) << "partialTxn" << true);
    ASSERT_BSONOBJ_EQ(oExpected, oplogEntries[0].getObject());

    oExpected = BSON("applyOps" << BSON_ARRAY(operation2.toBSON()) << "count" << 2);
    ASSERT_BSONOBJ_EQ(withEndOfTransactionMarker(oExpected), oplogEntries[1].getObject());
}

INSTANTIATE_TEST_SUITE_P(AllowEndOfTransaction,
                         OpObserverLargeTransactionEndOfTransactionTest,
                         testing::Bool());

TEST_F(OpObserverTest, OnRollbackInvalidatesDefaultRWConcernCache) {
    auto& rwcDefaults = ReadWriteConcernDefaults::get(getService());
    auto opCtx = getClient()->makeOperationContext();

    // Put initial defaults in the cache.
    {
        RWConcernDefault origDefaults;
        origDefaults.setUpdateOpTime(Timestamp(10, 20));
        origDefaults.setUpdateWallClockTime(Date_t::fromMillisSinceEpoch(1234));
        _lookupMock.setLookupCallReturnValue(std::move(origDefaults));
    }
    auto origCachedDefaults = rwcDefaults.getDefault(opCtx.get());
    ASSERT_EQ(Timestamp(10, 20), *origCachedDefaults.getUpdateOpTime());
    ASSERT_EQ(Date_t::fromMillisSinceEpoch(1234), *origCachedDefaults.getUpdateWallClockTime());

    // Change the mock's defaults, but don't invalidate the cache yet. The cache should still
    // return the original defaults.
    {
        RWConcernDefault newDefaults;
        newDefaults.setUpdateOpTime(Timestamp(50, 20));
        newDefaults.setUpdateWallClockTime(Date_t::fromMillisSinceEpoch(5678));
        _lookupMock.setLookupCallReturnValue(std::move(newDefaults));

        auto cachedDefaults = rwcDefaults.getDefault(opCtx.get());
        ASSERT_EQ(Timestamp(10, 20), *cachedDefaults.getUpdateOpTime());
        ASSERT_EQ(Date_t::fromMillisSinceEpoch(1234), *cachedDefaults.getUpdateWallClockTime());
    }

    // Rollback to a timestamp should invalidate the cache and getting the defaults should now
    // return the latest value.
    {
        OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
        OpObserver::RollbackObserverInfo rbInfo;
        opObserver.onReplicationRollback(opCtx.get(), rbInfo);
    }
    auto newCachedDefaults = rwcDefaults.getDefault(opCtx.get());
    ASSERT_EQ(Timestamp(50, 20), *newCachedDefaults.getUpdateOpTime());
    ASSERT_EQ(Date_t::fromMillisSinceEpoch(5678), *newCachedDefaults.getUpdateWallClockTime());
}

TEST_F(OpObserverTest, MagicRestoreNoOplog) {
    // Same as StartIndexBuildExpectedOplogEntry but with magicRestore = true.

    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();
    auto uuid = UUID::gen();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(boost::none, "test.coll");
    UUID indexBuildUUID = UUID::gen();

    auto indexes = makeSpecs(opCtx.get(), {"x", "a"});

    storageGlobalParams.magicRestore = true;

    // Should not write to the oplog with magicRestore = true;
    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onStartIndexBuild(
            opCtx.get(), nss, uuid, indexBuildUUID, indexes, /*fromMigrate=*/false);
        wunit.commit();
    }

    getNOplogEntries(opCtx.get(), 0);  // This asserts that there are 0 entries.

    storageGlobalParams.magicRestore = false;
}

TEST_F(OpObserverTest, OnCreateIndexReplicateLocalCatalogIdentifiers) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});

    for (bool enable : {false, true}) {
        unittest::ServerParameterGuard replicatedLocalCatalogIdentifiers(
            "featureFlagReplicateLocalCatalogIdentifiers", enable);
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onCreateIndex(opCtx.get(), nss, UUID::gen(), indexes[0], false);
        wunit.commit();
    }

    auto oplogEntries = getNOplogEntries(opCtx.get(), 2);
    auto disabledEntry = assertGet(OplogEntry::parse(oplogEntries[0]));
    auto enabledEntry = assertGet(OplogEntry::parse(oplogEntries[1]));

    auto expectedO = BSON("createIndexes" << "coll"
                                          << "v" << 2 << "key" << BSON("a" << 1) << "name"
                                          << "a_1");
    ASSERT_BSONOBJ_EQ(disabledEntry.getObject(), expectedO);
    ASSERT_BSONOBJ_EQ(enabledEntry.getObject(), expectedO);
    ASSERT_FALSE(disabledEntry.getObject2());
    auto enabledO2 = enabledEntry.getObject2();
    ASSERT(enabledO2);
    ASSERT_BSONOBJ_EQ(*enabledO2, BSON("indexIdent" << "1"));
}

TEST_F(OpObserverTest, OnCreateIndexTimeseriesFlag) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});

    for (bool timeseries : {false, true}) {
        unittest::ServerParameterGuard replicatedLocalCatalogIdentifiers(
            "featureFlagReplicateLocalCatalogIdentifiers", true);
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onCreateIndex(opCtx.get(), nss, UUID::gen(), indexes[0], false, timeseries);
        wunit.commit();
    }

    auto oplogEntries = getNOplogEntries(opCtx.get(), 2);
    ASSERT_FALSE(oplogEntries[0].getBoolField("isTimeseries"));
    ASSERT_TRUE(oplogEntries[1].getBoolField("isTimeseries"));
}

TEST_F(OpObserverTest, OnCreateIndexIncludesIndexIdent) {
    unittest::ServerParameterGuard replicatedLocalCatalogIdentifiers(
        "featureFlagReplicateLocalCatalogIdentifiers", true);

    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a", "a"});

    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        opObserver.onCreateIndex(opCtx.get(), nss, UUID::gen(), indexes[0], false);
        opObserver.onCreateIndex(opCtx.get(), nss, UUID::gen(), indexes[1], false);
        wunit.commit();
    }

    auto oplogEntries = getNOplogEntries(opCtx.get(), 2);
    auto entry1 = assertGet(OplogEntry::parse(oplogEntries[0]));
    auto entry2 = assertGet(OplogEntry::parse(oplogEntries[1]));

    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto indexIdentUniqueTag0 =
        storageEngine->getIndexIdentUniqueTag(indexes[0].indexIdent, nss.dbName());
    auto indexIdentUniqueTag1 =
        storageEngine->getIndexIdentUniqueTag(indexes[1].indexIdent, nss.dbName());

    ASSERT_BSONOBJ_EQ(*entry1.getObject2(), BSON("indexIdent" << indexIdentUniqueTag0));
    ASSERT_BSONOBJ_EQ(*entry2.getObject2(), BSON("indexIdent" << indexIdentUniqueTag1));
}

/**
 * IndexBuildOpParam is a uniform adapter type used for parameterized o2 ident tests for
 * on(Start/Commit/Abort)IndexBuild.
 */
struct IndexBuildOpParam {
    std::function<void(OperationContext*,
                       OpObserverImpl&,
                       const NamespaceString&,
                       const UUID& indexBuildUUID,
                       const std::vector<IndexBuildInfo>&)>
        invoke;
};

class IndexBuildOplogO2Test : public OpObserverTest,
                              public testing::WithParamInterface<IndexBuildOpParam> {
protected:
    void invokeOp(OperationContext* opCtx,
                  OpObserverImpl& observer,
                  const NamespaceString& nss,
                  const std::vector<IndexBuildInfo>& indexes,
                  const UUID& indexBuildUUID = UUID::gen()) {
        GetParam().invoke(opCtx, observer, nss, indexBuildUUID, indexes);
    }
};

// o2 contains indexIdent when featureFlagReplicateLocalCatalogIdentifiers is enabled;
// o2 is absent when the flag is disabled.
TEST_P(IndexBuildOplogO2Test, IncludesIndexIdentWithReplicateLocalCatalogIdentifiersEnabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a", "a"});

    {
        AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
        WriteUnitOfWork wunit(opCtx.get());
        {
            // With the flag enabled, o2 with indexIdent expected.
            unittest::ServerParameterGuard flagEnabled(
                "featureFlagReplicateLocalCatalogIdentifiers", true);
            invokeOp(opCtx.get(), opObserver, nss, {indexes[0]});
        }
        {
            // With the flag disabled, no o2 entry is expected.
            unittest::ServerParameterGuard flagDisabled(
                "featureFlagReplicateLocalCatalogIdentifiers", false);
            invokeOp(opCtx.get(), opObserver, nss, {indexes[1]});
        }
        wunit.commit();
    }

    auto oplogEntries = getNOplogEntries(opCtx.get(), 2);
    auto entry1 = assertGet(OplogEntry::parse(oplogEntries[0]));
    auto entry2 = assertGet(OplogEntry::parse(oplogEntries[1]));

    ASSERT_TRUE(entry1.getObject2());
    auto indexesElemVec = entry1.getObject2()->getField("indexes").Array();
    ASSERT_EQ(indexesElemVec.size(), 1);
    auto indexElemObj = indexesElemVec[0].Obj();
    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto indexIdentUniqueTag =
        storageEngine->getIndexIdentUniqueTag(indexes[0].indexIdent, nss.dbName());
    EXPECT_EQ(indexElemObj.getField("indexIdent").str(), indexIdentUniqueTag);
    EXPECT_FALSE(entry2.getObject2());
}

// With featureFlagPrimaryDrivenIndexBuilds enabled, o2 includes an internalIdents sub-object
// containing sorterIdent, sideWritesIdent, and skippedRecordsIdent.
TEST_P(IndexBuildOplogO2Test, IncludesInternalIdentsWhenPrimaryDrivenEnabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    // Enable flags *after* constructing the WUOW. Enabling featureFlagPrimaryDrivenIndexBuilds
    // before WUOW construction puts it in grouped-oplog mode; the operation then writes a direct
    // command oplog entry first, and onBatchedWriteCommit starts with non-empty reservedOpTimes
    // which trips the ReservedTimes invariant.
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]});
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto indexesElemVec = entry.getObject2()->getField("indexes").Array();
    ASSERT_EQ(indexesElemVec.size(), 1);

    auto indexElemObj = indexesElemVec[0].Obj();
    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto indexIdentUniqueTag =
        storageEngine->getIndexIdentUniqueTag(indexes[0].indexIdent, nss.dbName());
    EXPECT_EQ(indexElemObj.getField("indexIdent").str(), indexIdentUniqueTag);

    ASSERT_BSONOBJ_EQ(indexElemObj.getObjectField("internalIdents"),
                      BSON("sorterIdent" << *indexes[0].sorterIdent << "sideWritesIdent"
                                         << *indexes[0].sideWritesIdent << "skippedRecordsIdent"
                                         << *indexes[0].skippedRecordsIdent));
}

// With both featureFlagPrimaryDrivenIndexBuilds and featureFlagResumablePrimaryDrivenIndexBuilds
// enabled, o2 carries a 'indexBuildIdent' whose value matches
// 'internal-indexBuild-<indexBuildUUID>'.
TEST_P(IndexBuildOplogO2Test, EmitsTopLevelIndexBuildIdentWhenResumabilityEnabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});
    const auto indexBuildUUID = UUID::gen();

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard resumableEnabled("featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]}, indexBuildUUID);
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto o2 = *entry.getObject2();

    // Top-level indexBuildIdent is present and matches the deterministic format.
    EXPECT_EQ(o2.getStringField("indexBuildIdent"),
              mongo::ident::generateNewIndexBuildIdent(indexBuildUUID));
}

// With featureFlagPrimaryDrivenIndexBuilds enabled but
// featureFlagResumablePrimaryDrivenIndexBuilds disabled, o2 carries internalIdents but omits
// the 'indexBuildIdent'.
TEST_P(IndexBuildOplogO2Test, OmitsIndexBuildIdentWhenResumabilityDisabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    // featureFlagResumablePrimaryDrivenIndexBuilds intentionally NOT enabled.
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]});
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto o2 = *entry.getObject2();

    // internalIdents still populated (gated on primary-driven flag alone).
    auto internalIdents = o2.getField("indexes").Array()[0].Obj().getObjectField("internalIdents");
    EXPECT_FALSE(internalIdents.isEmpty());

    // indexBuildIdent must not be emitted — neither at top level nor nested.
    EXPECT_FALSE(o2.hasField("indexBuildIdent"));
    EXPECT_FALSE(internalIdents.hasField("indexBuildIdent"));
}

// With featureFlagPrimaryDrivenIndexBuilds disabled, o2 carries indexIdent but no
// internalIdents and no top-level indexBuildIdent, regardless of the resumable flag.
TEST_P(IndexBuildOplogO2Test, OmitsIndexBuildIdentWhenPrimaryDrivenDisabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    // featureFlagPrimaryDrivenIndexBuilds intentionally NOT enabled. Enabling resumable alone
    // should not leak indexBuildIdent either.
    unittest::ServerParameterGuard resumableEnabled("featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]});
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto o2 = *entry.getObject2();
    EXPECT_FALSE(o2.hasField("indexBuildIdent"));
    EXPECT_FALSE(o2.getField("indexes").Array()[0].Obj().hasField("internalIdents"));
}

// With featureFlagReplicateLocalCatalogIdentifiers disabled, no o2 object is emitted at all
// (so indexBuildIdent is absent) even with both PDIB flags enabled.
TEST_P(IndexBuildOplogO2Test, NoO2WhenReplicateLocalCatalogIdentifiersDisabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard resumableEnabled("featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true);
    unittest::ServerParameterGuard replicatedCatalogIdentsDisabled(
        "featureFlagReplicateLocalCatalogIdentifiers", false);
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]});
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    EXPECT_FALSE(entry.getObject2());
}

// With both PDIB flags enabled and a multi-index build, exactly one top-level indexBuildIdent
// is emitted on o2 and it matches 'internal-indexBuild-<indexBuildUUID>'. Each index still
// carries its own per-index internalIdents block.
TEST_P(IndexBuildOplogO2Test, MultipleIndexesEmitsSingleTopLevelIndexBuildIdent) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"x", "y"});
    const auto indexBuildUUID = UUID::gen();

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard resumableEnabled("featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, indexes, indexBuildUUID);
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto o2 = *entry.getObject2();

    EXPECT_EQ(o2.getStringField("indexBuildIdent"),
              mongo::ident::generateNewIndexBuildIdent(indexBuildUUID));
}

// End-to-end: emit via OpObserverImpl, re-parse the resulting oplog entry through
// IndexBuildOplogEntry::parse, and assert the parsed indexBuildIdent matches
// ident::generateNewIndexBuildIdent(indexBuildUUID).
TEST_P(IndexBuildOplogO2Test, EmitThenParseRoundTripsIndexBuildIdent) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});
    const auto indexBuildUUID = UUID::gen();

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard resumableEnabled("featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]}, indexBuildUUID);
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(opCtx.get(), entry));
    ASSERT_TRUE(parsed.indexBuildIdent);
    EXPECT_EQ(*parsed.indexBuildIdent, mongo::ident::generateNewIndexBuildIdent(indexBuildUUID));
}

// Unique indexes additionally include constraintViolationsIdent in internalIdents.
TEST_P(IndexBuildOplogO2Test, IncludesConstraintViolationsIdentForUniqueIndexes) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();

    // Build a unique index — the constructor will automatically populate
    // constraintViolationsIdent because the spec has "unique: true".
    auto uniqueSpec =
        BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1" << "unique" << true);
    IndexBuildInfo indexBuildInfo(uniqueSpec, "index-1", *storageEngine);

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, {indexBuildInfo});
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto indexesElemVec = entry.getObject2()->getField("indexes").Array();
    ASSERT_EQ(indexesElemVec.size(), 1);

    auto indexElemObj = indexesElemVec[0].Obj();
    ASSERT_BSONOBJ_EQ(indexElemObj.getObjectField("internalIdents"),
                      BSON("sorterIdent" << *indexBuildInfo.sorterIdent << "sideWritesIdent"
                                         << *indexBuildInfo.sideWritesIdent << "skippedRecordsIdent"
                                         << *indexBuildInfo.skippedRecordsIdent
                                         << "constraintViolationsIdent"
                                         << *indexBuildInfo.constraintViolationsIdent));
}

// Multiple indexes in one oplog entry each carry their own ident data.
TEST_P(IndexBuildOplogO2Test, MultipleIndexesIncludesAllIdents) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"x", "y"});
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invokeOp(opCtx.get(), opObserver, nss, indexes);
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto indexesElemVec = entry.getObject2()->getField("indexes").Array();
    ASSERT_EQ(indexesElemVec.size(), 2);

    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    for (size_t i = 0; i < indexes.size(); ++i) {
        auto indexElemObj = indexesElemVec[i].Obj();
        auto indexIdentUniqueTag =
            storageEngine->getIndexIdentUniqueTag(indexes[i].indexIdent, nss.dbName());
        EXPECT_EQ(indexElemObj.getField("indexIdent").str(), indexIdentUniqueTag);
        EXPECT_TRUE(indexElemObj.hasField("internalIdents"));
        auto internalIdents = indexElemObj.getObjectField("internalIdents");
        EXPECT_EQ(internalIdents.getStringField("sorterIdent"), *indexes[i].sorterIdent);
        EXPECT_EQ(internalIdents.getStringField("sideWritesIdent"), *indexes[i].sideWritesIdent);
        EXPECT_EQ(internalIdents.getStringField("skippedRecordsIdent"),
                  *indexes[i].skippedRecordsIdent);
    }
}

// When featureFlagPrimaryDrivenIndexBuilds is disabled, o2 carries indexIdent but no
// internalIdents (sorterIdent, sideWritesIdent, etc.).
TEST_P(IndexBuildOplogO2Test, NoInternalIdentsWhenPrimaryDrivenDisabled) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto indexes = makeSpecs(opCtx.get(), {"a"});
    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    // featureFlagPrimaryDrivenIndexBuilds intentionally NOT enabled
    invokeOp(opCtx.get(), opObserver, nss, {indexes[0]});
    wunit.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_TRUE(entry.getObject2());
    auto indexesElemVec = entry.getObject2()->getField("indexes").Array();
    ASSERT_EQ(indexesElemVec.size(), 1);

    auto indexElemObj = indexesElemVec[0].Obj();
    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto indexIdentUniqueTag =
        storageEngine->getIndexIdentUniqueTag(indexes[0].indexIdent, nss.dbName());
    EXPECT_EQ(indexElemObj.getField("indexIdent").str(), indexIdentUniqueTag);
    // internalIdents must be absent when primary-driven index builds are not enabled.
    EXPECT_FALSE(indexElemObj.hasField("internalIdents"));
}

// Helper for the invariant death tests below. Builds a unique IndexBuildInfo and then clears
// constraintViolationsIdent to simulate a missing ident, then calls invoke().
// setIndexBuildO2 (shared by start/commit/abort) invariants that unique indexes always carry
// constraintViolationsIdent when primary-driven builds are active.
void runMissingConstraintViolationsIdentDeathTest(
    std::function<void(OperationContext*,
                       OpObserverImpl&,
                       const NamespaceString&,
                       const std::vector<IndexBuildInfo>&)> invoke) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto opCtx = cc().makeOperationContext();

    auto nss = NamespaceString::createNamespaceString_forTest("test.coll");
    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();

    auto uniqueSpec =
        BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1" << "unique" << true);
    IndexBuildInfo indexBuildInfo(uniqueSpec, "index-1", *storageEngine);
    // Clear constraintViolationsIdent to simulate it being absent.
    indexBuildInfo.setInternalIdents(*indexBuildInfo.sorterIdent,
                                     *indexBuildInfo.sideWritesIdent,
                                     *indexBuildInfo.skippedRecordsIdent,
                                     boost::none);

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    WriteUnitOfWork wunit(opCtx.get());
    unittest::ServerParameterGuard primaryDrivenEnabled("featureFlagPrimaryDrivenIndexBuilds",
                                                        true);
    unittest::ServerParameterGuard replicatedCatalogIdents(
        "featureFlagReplicateLocalCatalogIdentifiers", true);
    invoke(opCtx.get(), opObserver, nss, {indexBuildInfo});
}

using OpObserverIndexBuildDeathTest = OpObserverTest;

DEATH_TEST_F(OpObserverIndexBuildDeathTest,
             OnStartIndexBuildInvariantIfUniqueIndexMissingConstraintViolationsIdent,
             "invariant") {
    runMissingConstraintViolationsIdentDeathTest([](OperationContext* opCtx,
                                                    OpObserverImpl& observer,
                                                    const NamespaceString& nss,
                                                    const std::vector<IndexBuildInfo>& indexes) {
        observer.onStartIndexBuild(opCtx, nss, UUID::gen(), UUID::gen(), indexes, false);
    });
}

using OpObserverIndexBuildDeathTest = OpObserverTest;

DEATH_TEST_F(OpObserverIndexBuildDeathTest,
             OnCommitIndexBuildInvariantIfUniqueIndexMissingConstraintViolationsIdent,
             "invariant") {
    runMissingConstraintViolationsIdentDeathTest([](OperationContext* opCtx,
                                                    OpObserverImpl& observer,
                                                    const NamespaceString& nss,
                                                    const std::vector<IndexBuildInfo>& indexes) {
        observer.onCommitIndexBuild(opCtx, nss, UUID::gen(), UUID::gen(), indexes, {}, false);
    });
}

DEATH_TEST_F(OpObserverIndexBuildDeathTest,
             OnAbortIndexBuildInvariantIfUniqueIndexMissingConstraintViolationsIdent,
             "invariant") {
    runMissingConstraintViolationsIdentDeathTest([](OperationContext* opCtx,
                                                    OpObserverImpl& observer,
                                                    const NamespaceString& nss,
                                                    const std::vector<IndexBuildInfo>& indexes) {
        Status cause(ErrorCodes::OperationFailed, "index build failed");
        observer.onAbortIndexBuild(opCtx, nss, UUID::gen(), UUID::gen(), indexes, cause, false);
    });
}

INSTANTIATE_TEST_SUITE_P(
    OnStartIndexBuild,
    IndexBuildOplogO2Test,
    testing::Values(IndexBuildOpParam{[](OperationContext* opCtx,
                                         OpObserverImpl& observer,
                                         const NamespaceString& nss,
                                         const UUID& indexBuildUUID,
                                         const std::vector<IndexBuildInfo>& indexes) {
        observer.onStartIndexBuild(opCtx, nss, UUID::gen(), indexBuildUUID, indexes, false);
    }}));

INSTANTIATE_TEST_SUITE_P(
    OnCommitIndexBuild,
    IndexBuildOplogO2Test,
    testing::Values(IndexBuildOpParam{[](OperationContext* opCtx,
                                         OpObserverImpl& observer,
                                         const NamespaceString& nss,
                                         const UUID& indexBuildUUID,
                                         const std::vector<IndexBuildInfo>& indexes) {
        observer.onCommitIndexBuild(opCtx, nss, UUID::gen(), indexBuildUUID, indexes, {}, false);
    }}));

INSTANTIATE_TEST_SUITE_P(
    OnAbortIndexBuild,
    IndexBuildOplogO2Test,
    testing::Values(IndexBuildOpParam{[](OperationContext* opCtx,
                                         OpObserverImpl& observer,
                                         const NamespaceString& nss,
                                         const UUID& indexBuildUUID,
                                         const std::vector<IndexBuildInfo>& indexes) {
        Status cause(ErrorCodes::OperationFailed, "index build failed");
        observer.onAbortIndexBuild(opCtx, nss, UUID::gen(), indexBuildUUID, indexes, cause, false);
    }}));

TEST_F(OpObserverTest, OnContainerInsert) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerInsert(opCtx.get(), ident, key1, value1);
    opObserver.onContainerInsert(opCtx.get(), ident, key2, value2);

    auto entries = getNOplogEntries(opCtx.get(), 2);
    auto entry1 = assertGet(OplogEntry::parse(entries[0]));
    auto entry2 = assertGet(OplogEntry::parse(entries[1]));

    ASSERT_EQ(entry1.getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(entry2.getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(entry1.getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(entry2.getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = entry1.getObject();
    ASSERT_EQ(entry1Object.nFields(), 2);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);

    auto entry2Object = entry2.getObject();
    ASSERT_EQ(entry2Object.nFields(), 2);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
    auto entry2Value = entry2Object["v"];
    ASSERT_EQ(entry2Value.type(), BSONType::binData);
    ASSERT_EQ(entry2Value.binDataType(), BinDataType::BinDataGeneral);
    int entry2ValueBinDataLength;
    auto entry2ValueBinData = entry2Value.binData(entry2ValueBinDataLength);
    ASSERT_EQ(std::string(entry2ValueBinData, entry2ValueBinDataLength), value2);
}

TEST_F(OpObserverTest, OnContainerInsertRange) {
    // TODO SERVER-134951 Remove check for enable
    unittest::ServerParameterGuard batchedContainerWritesEnabled{
        "featureFlagBatchedContainerWrites", true};

    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    static constexpr auto ident = "ident"sv;
    static constexpr int64_t startKey = 100;
    // Backing storage for the non-owning value views; must outlive the onContainerInsert() call.
    const std::string value0 = "a";
    const std::string value1 = "bb";
    const std::string value2 = "ccc";
    const std::vector<std::span<const char>> vals{
        std::span<const char>{value0.data(), value0.size()},
        std::span<const char>{value1.data(), value1.size()},
        std::span<const char>{value2.data(), value2.size()},
    };

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerInsert(opCtx.get(), ident, startKey, vals);

    // A range insert produces a single oplog entry covering the contiguous key range.
    const auto entries = getNOplogEntries(opCtx.get(), 1);
    const auto entry = assertGet(OplogEntry::parse(entries[0]));

    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(entry.getEntry().getContainer(), std::string_view{ident});

    // "o": { "k": <NumberLong startKey>, "v": [BinData(value0), BinData(value1), BinData(value2)] }
    const auto o = entry.getObject();
    ASSERT_EQ(o.nFields(), 2);

    const auto k = o["k"];
    ASSERT_EQ(k.type(), BSONType::numberLong);
    ASSERT_EQ(k.numberLong(), startKey);

    const auto v = o["v"];
    ASSERT_EQ(v.type(), BSONType::array);
    const std::vector<std::string> expected{value0, value1, value2};
    const auto arr = v.Array();
    ASSERT_EQ(arr.size(), expected.size());
    for (size_t i = 0; i < arr.size(); ++i) {
        EXPECT_EQ(arr[i].type(), BSONType::binData);
        EXPECT_EQ(arr[i].binDataType(), BinDataType::BinDataGeneral);
        int len;
        const auto data = arr[i].binData(len);
        EXPECT_EQ(std::string(data, len), expected[i]);
    }
}

// TODO SERVER-134951 Remove feature disabled test
TEST_F(OpObserverTest, OnContainerInsertRangeFeatureFlagDisabled) {
    unittest::ServerParameterGuard batchedContainerWritesDisabled{
        "featureFlagBatchedContainerWrites", false};

    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    static constexpr auto ident = "ident";
    static constexpr int64_t startKey = 100;
    const std::string value0 = "a";
    const std::string value1 = "bb";
    const std::string value2 = "ccc";
    const std::vector<std::span<const char>> vals{
        std::span<const char>{value0.data(), value0.size()},
        std::span<const char>{value1.data(), value1.size()},
        std::span<const char>{value2.data(), value2.size()},
    };

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerInsert(opCtx.get(), ident, startKey, vals);

    // With the feature disabled we must not emit the array format; instead each value produces its
    // own scalar oplog entry across the contiguous key range.
    const auto entries = getNOplogEntries(opCtx.get(), 3);
    const std::vector<std::string> expected{value0, value1, value2};
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto entry = assertGet(OplogEntry::parse(entries[i]));
        EXPECT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerInsert);
        EXPECT_EQ(entry.getEntry().getContainer(), std::string_view{ident});

        const auto o = entry.getObject();
        EXPECT_EQ(o.nFields(), 2);

        const auto k = o["k"];
        EXPECT_EQ(k.type(), BSONType::numberLong);
        EXPECT_EQ(k.numberLong(), startKey + static_cast<int64_t>(i));

        const auto v = o["v"];
        EXPECT_EQ(v.type(), BSONType::binData);
        EXPECT_EQ(v.binDataType(), BinDataType::BinDataGeneral);
        int len;
        const auto data = v.binData(len);
        EXPECT_EQ(std::string(data, len), expected[i]);
    }
}

TEST_F(OpObserverTest, OnContainerInsertKeyArray) {
    // TODO SERVER-134951 Remove check for enable
    unittest::ServerParameterGuard batchedContainerWritesEnabled{
        "featureFlagBatchedContainerWrites", true};

    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    static constexpr auto ident = "ident"sv;
    // Backing storage for the non-owning key views; must outlive the onContainerInsert() call.
    const std::string key0 = "K0";
    const std::string key1 = "K1";
    const std::string key2 = "K2";
    const std::vector<std::span<const char>> keys{
        std::span<const char>{key0.data(), key0.size()},
        std::span<const char>{key1.data(), key1.size()},
        std::span<const char>{key2.data(), key2.size()},
    };
    const std::string value;

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerInsert(
        opCtx.get(), ident, keys, std::span<const char>{value.data(), value.size()});

    // An array-keyed insert produces a single oplog entry carrying the key array.
    const auto entries = getNOplogEntries(opCtx.get(), 1);
    const auto entry = assertGet(OplogEntry::parse(entries[0]));

    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(entry.getEntry().getContainer(), std::string_view{ident});

    // "o": { "k": [BinData(key0), BinData(key1), BinData(key2)] }
    const auto o = entry.getObject();
    ASSERT_EQ(o.nFields(), 1) << o;

    const auto k = o["k"];
    ASSERT_EQ(k.type(), BSONType::array) << k;
    const std::vector<std::string> expected{key0, key1, key2};
    const auto arr = k.Array();
    ASSERT_EQ(arr.size(), expected.size());
    for (size_t i = 0; i < arr.size(); ++i) {
        EXPECT_EQ(arr[i].type(), BSONType::binData) << k;
        EXPECT_EQ(arr[i].binDataType(), BinDataType::BinDataGeneral) << k;
        int len;
        const auto data = arr[i].binData(len);
        EXPECT_EQ(std::string(data, len), expected[i]) << k;
    }

    ASSERT_TRUE(o["v"].eoo()) << o;
}

// TODO SERVER-134951 Remove feature disabled test
TEST_F(OpObserverTest, OnContainerInsertKeyArrayFeatureFlagDisabled) {
    unittest::ServerParameterGuard batchedContainerWritesDisabled{
        "featureFlagBatchedContainerWrites", false};

    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    static constexpr auto ident = "ident"sv;
    const std::string key0 = "K0";
    const std::string key1 = "K1";
    const std::string key2 = "K2";
    const std::vector<std::span<const char>> keys{
        std::span<const char>{key0.data(), key0.size()},
        std::span<const char>{key1.data(), key1.size()},
        std::span<const char>{key2.data(), key2.size()},
    };
    const std::string value;

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerInsert(
        opCtx.get(), ident, keys, std::span<const char>{value.data(), value.size()});

    // With the feature disabled we must not emit the array format; instead each key produces its
    // own scalar oplog entry, all sharing the same value.
    const auto entries = getNOplogEntries(opCtx.get(), 3);
    const std::vector<std::string> expected{key0, key1, key2};
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto entry = assertGet(OplogEntry::parse(entries[i]));
        EXPECT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerInsert);
        EXPECT_EQ(entry.getEntry().getContainer(), std::string_view{ident});

        const auto o = entry.getObject();
        EXPECT_EQ(o.nFields(), 2) << o;

        {
            const auto k = o["k"];
            EXPECT_EQ(k.type(), BSONType::binData) << k;
            EXPECT_EQ(k.binDataType(), BinDataType::BinDataGeneral) << k;
            int klen;
            const auto kdata = k.binData(klen);
            EXPECT_EQ(std::string_view(kdata, klen), expected[i]) << k;
        }

        {
            const auto v = o["v"];
            EXPECT_EQ(v.type(), BSONType::binData) << v;
            EXPECT_EQ(v.binDataType(), BinDataType::BinDataGeneral) << v;
            int vlen;
            const auto vdata = v.binData(vlen);
            EXPECT_EQ(std::string_view(vdata, vlen), value) << v;
        }
    }
}

TEST_F(OpObserverTest, OnContainerDeleteKeyArray) {
    // TODO SERVER-134951 Remove check for enable
    unittest::ServerParameterGuard batchedContainerWritesEnabled{
        "featureFlagBatchedContainerWrites", true};

    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    static constexpr auto ident = "ident"sv;
    // Backing storage for the non-owning key views; must outlive the onContainerDelete() call.
    const std::string key0 = "K0";
    const std::string key1 = "K1";
    const std::string key2 = "K2";
    const std::vector<std::span<const char>> keys{
        std::span<const char>{key0.data(), key0.size()},
        std::span<const char>{key1.data(), key1.size()},
        std::span<const char>{key2.data(), key2.size()},
    };

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerDelete(opCtx.get(), ident, keys);

    // An array-keyed delete produces a single oplog entry carrying the key array.
    const auto entries = getNOplogEntries(opCtx.get(), 1);
    const auto entry = assertGet(OplogEntry::parse(entries[0]));

    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(entry.getEntry().getContainer(), std::string_view{ident});

    // "o": { "k": [BinData(key0), BinData(key1), BinData(key2)] }
    const auto o = entry.getObject();
    ASSERT_EQ(o.nFields(), 1);

    const auto k = o["k"];
    ASSERT_EQ(k.type(), BSONType::array);
    const std::vector<std::string> expected{key0, key1, key2};
    const auto arr = k.Array();
    ASSERT_EQ(arr.size(), expected.size());
    for (size_t i = 0; i < arr.size(); ++i) {
        EXPECT_EQ(arr[i].type(), BSONType::binData);
        EXPECT_EQ(arr[i].binDataType(), BinDataType::BinDataGeneral);
        int len;
        const auto data = arr[i].binData(len);
        EXPECT_EQ(std::string(data, len), expected[i]);
    }
}

// TODO SERVER-134951 Remove feature disabled test
TEST_F(OpObserverTest, OnContainerDeleteKeyArrayFeatureFlagDisabled) {
    unittest::ServerParameterGuard batchedContainerWritesDisabled{
        "featureFlagBatchedContainerWrites", false};

    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    static constexpr auto ident = "ident"sv;
    const std::string key0 = "K0";
    const std::string key1 = "K1";
    const std::string key2 = "K2";
    const std::vector<std::span<const char>> keys{
        std::span<const char>{key0.data(), key0.size()},
        std::span<const char>{key1.data(), key1.size()},
        std::span<const char>{key2.data(), key2.size()},
    };

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerDelete(opCtx.get(), ident, keys);

    // With the feature disabled we must not emit the array format; instead each key produces its
    // own scalar oplog entry.
    const auto entries = getNOplogEntries(opCtx.get(), 3);
    const std::vector<std::string> expected{key0, key1, key2};
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto entry = assertGet(OplogEntry::parse(entries[i]));
        EXPECT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerDelete);
        EXPECT_EQ(entry.getEntry().getContainer(), std::string_view{ident});

        const auto o = entry.getObject();
        EXPECT_EQ(o.nFields(), 1);

        const auto k = o["k"];
        EXPECT_EQ(k.type(), BSONType::binData);
        EXPECT_EQ(k.binDataType(), BinDataType::BinDataGeneral);
        int len;
        const auto data = k.binData(len);
        EXPECT_EQ(std::string(data, len), expected[i]);
    }
}

TEST_F(OpObserverTest, OnContainerDelete) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerDelete(opCtx.get(), ident, key1);
    opObserver.onContainerDelete(opCtx.get(), ident, key2);

    auto entries = getNOplogEntries(opCtx.get(), 2);
    auto entry1 = assertGet(OplogEntry::parse(entries[0]));
    auto entry2 = assertGet(OplogEntry::parse(entries[1]));

    ASSERT_EQ(entry1.getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(entry2.getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(entry1.getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(entry2.getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = entry1.getObject();
    ASSERT_EQ(entry1Object.nFields(), 1);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);

    auto entry2Object = entry2.getObject();
    ASSERT_EQ(entry2Object.nFields(), 1);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
}

TEST_F(OpObserverTest, OnContainerUpdate) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    OpObserverImpl opObserver{std::make_unique<OperationLoggerImpl>()};
    opObserver.onContainerUpdate(opCtx.get(), ident, key1, value1);
    opObserver.onContainerUpdate(opCtx.get(), ident, key2, value2);

    auto entries = getNOplogEntries(opCtx.get(), 2);
    auto entry1 = assertGet(OplogEntry::parse(entries[0]));
    auto entry2 = assertGet(OplogEntry::parse(entries[1]));

    ASSERT_EQ(entry1.getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(entry2.getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(entry1.getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(entry2.getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = entry1.getObject();
    ASSERT_EQ(entry1Object.nFields(), 3);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);
    ASSERT_EQ(entry1Object["$v"].numberLong(), 1LL);

    auto entry2Object = entry2.getObject();
    ASSERT_EQ(entry2Object.nFields(), 3);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
    auto entry2Value = entry2Object["v"];
    ASSERT_EQ(entry2Value.type(), BSONType::binData);
    ASSERT_EQ(entry2Value.binDataType(), BinDataType::BinDataGeneral);
    int entry2ValueBinDataLength;
    auto entry2ValueBinData = entry2Value.binData(entry2ValueBinDataLength);
    ASSERT_EQ(std::string(entry2ValueBinData, entry2ValueBinDataLength), value2);
    ASSERT_EQ(entry2Object["$v"].numberLong(), 1LL);
}

TEST_F(OpObserverTest, onDropIdent) {
    OpObserverImpl opObserver(std::make_unique<OperationLoggerImpl>());
    auto uniqueOpCtx = cc().makeOperationContext();
    OperationContext* opCtx = uniqueOpCtx.get();
    const std::string myIdent = "my-ident";


    repl::OpTime dropIdentOpTime;
    {
        Lock::GlobalLock globalLock(opCtx, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        opObserver.onReplicatedIdentDrop(opCtx, myIdent, dropIdentOpTime);
        wuow.commit();
    }

    // Check the produced oplog entry.
    auto oplogEntry = getSingleOplogEntry(opCtx);
    auto o = oplogEntry.getObjectField("o");
    auto oExpected = BSON("dropIdent" << myIdent);
    ASSERT_BSONOBJ_EQ(oExpected, o);

    // Check the produced op time.
    ASSERT(!dropIdentOpTime.isNull());
    ASSERT_EQUALS(repl::ReplClientInfo::forClient(&cc()).getLastOp(), dropIdentOpTime);
}

TEST_F(BatchedWriteOutputsTest, OnContainerInsertBatched) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};
    WriteUnitOfWork wuow{opCtx.get(), WriteUnitOfWork::OplogEntryGroupType::atomicGroup};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    opCtx->getServiceContext()->getOpObserver()->onContainerInsert(
        opCtx.get(), ident, key1, value1);
    opCtx->getServiceContext()->getOpObserver()->onContainerInsert(
        opCtx.get(), ident, key2, value2);

    wuow.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 2);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 2);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
    auto entry2Value = entry2Object["v"];
    ASSERT_EQ(entry2Value.type(), BSONType::binData);
    ASSERT_EQ(entry2Value.binDataType(), BinDataType::BinDataGeneral);
    int entry2ValueBinDataLength;
    auto entry2ValueBinData = entry2Value.binData(entry2ValueBinDataLength);
    ASSERT_EQ(std::string(entry2ValueBinData, entry2ValueBinDataLength), value2);
}

TEST_F(BatchedWriteOutputsTest, OnContainerDeleteBatched) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};
    WriteUnitOfWork wuow{opCtx.get(), WriteUnitOfWork::OplogEntryGroupType::atomicGroup};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";

    opCtx->getServiceContext()->getOpObserver()->onContainerDelete(opCtx.get(), ident, key1);
    opCtx->getServiceContext()->getOpObserver()->onContainerDelete(opCtx.get(), ident, key2);

    wuow.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 1);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 1);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
}

TEST_F(BatchedWriteOutputsTest, OnContainerUpdateBatched) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock{opCtx.get(), LockMode::MODE_IX};
    WriteUnitOfWork wuow{opCtx.get(), WriteUnitOfWork::OplogEntryGroupType::atomicGroup};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    opCtx->getServiceContext()->getOpObserver()->onContainerUpdate(
        opCtx.get(), ident, key1, value1);
    opCtx->getServiceContext()->getOpObserver()->onContainerUpdate(
        opCtx.get(), ident, key2, value2);

    wuow.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 3);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);
    ASSERT_EQ(entry1Object["$v"].numberLong(), 1LL);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 3);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
    auto entry2Value = entry2Object["v"];
    ASSERT_EQ(entry2Value.type(), BSONType::binData);
    ASSERT_EQ(entry2Value.binDataType(), BinDataType::BinDataGeneral);
    int entry2ValueBinDataLength;
    auto entry2ValueBinData = entry2Value.binData(entry2ValueBinDataLength);
    ASSERT_EQ(std::string(entry2ValueBinData, entry2ValueBinDataLength), value2);
    ASSERT_EQ(entry2Object["$v"].numberLong(), 1LL);
}

TEST_F(BatchedWriteOutputsTest, OnContainerInsertDeleteBatchedWithInsertDeleteUpdate) {
    auto opCtx = cc().makeOperationContext();
    reset(opCtx.get(), _nss);
    reset(opCtx.get(), NamespaceString::kRsOplogNamespace);
    AutoGetCollection coll{opCtx.get(), _nss, LockMode::MODE_IX};
    WriteUnitOfWork wuow{opCtx.get(), WriteUnitOfWork::OplogEntryGroupType::atomicGroup};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    opCtx->getServiceContext()->getOpObserver()->onContainerInsert(
        opCtx.get(), ident, key1, value1);
    opCtx->getServiceContext()->getOpObserver()->onContainerDelete(opCtx.get(), ident, key2);
    {
        std::vector<InsertStatement> insert;
        insert.emplace_back(BSON("_id" << 0));
        opCtx->getServiceContext()->getOpObserver()->onInserts(
            opCtx.get(),
            *coll,
            insert.begin(),
            insert.end(),
            {},
            std::vector<bool>(insert.size(), false),
            false);
    }
    {
        auto doc = BSON("_id" << 1);
        opCtx->getServiceContext()->getOpObserver()->onDelete(opCtx.get(),
                                                              *coll,
                                                              kUninitializedStmtId,
                                                              doc,
                                                              getDocumentKey(*coll, doc),
                                                              OplogDeleteEntryArgs{});
    }
    {
        auto doc = BSON("_id" << 2);
        CollectionUpdateArgs collUpdateArgs{doc};
        collUpdateArgs.criteria = doc;
        collUpdateArgs.update = BSON("a" << 2);
        opCtx->getServiceContext()->getOpObserver()->onUpdate(
            opCtx.get(), OplogUpdateEntryArgs{&collUpdateArgs, *coll});
    }

    wuow.commit();

    auto entry = assertGet(OplogEntry::parse(getNOplogEntries(opCtx.get(), 1)[0]));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 5);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 2);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 1);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);

    ASSERT_EQ(innerEntries[2].getOpType(), repl::OpTypeEnum::kInsert);
    ASSERT_BSONOBJ_EQ(innerEntries[2].getObject(), BSON("_id" << 0));
    ASSERT_EQ(innerEntries[3].getOpType(), repl::OpTypeEnum::kDelete);
    ASSERT_BSONOBJ_EQ(innerEntries[3].getObject(), BSON("_id" << 1));
    ASSERT_EQ(innerEntries[4].getOpType(), repl::OpTypeEnum::kUpdate);
    ASSERT_BSONOBJ_EQ(innerEntries[4].getObject(), BSON("a" << 2));
}

TEST_F(OpObserverTransactionTest, OnContainerInsert) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "insert");

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    opObserver().onContainerInsert(opCtx(), ident, key1, value1);
    opObserver().onContainerInsert(opCtx(), ident, key2, value2);

    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto entryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(entryObj);

    auto entry = assertGet(OplogEntry::parse(entryObj));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 2);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 2);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
    auto entry2Value = entry2Object["v"];
    ASSERT_EQ(entry2Value.type(), BSONType::binData);
    ASSERT_EQ(entry2Value.binDataType(), BinDataType::BinDataGeneral);
    int entry2ValueBinDataLength;
    auto entry2ValueBinData = entry2Value.binData(entry2ValueBinDataLength);
    ASSERT_EQ(std::string(entry2ValueBinData, entry2ValueBinDataLength), value2);
}

TEST_F(OpObserverTransactionTest, OnContainerDelete) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "delete");

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";

    opObserver().onContainerDelete(opCtx(), ident, key1);
    opObserver().onContainerDelete(opCtx(), ident, key2);

    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto entryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(entryObj);

    auto entry = assertGet(OplogEntry::parse(entryObj));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 1);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 1);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
}

TEST_F(OpObserverTransactionTest, OnContainerUpdate) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "update");

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    opObserver().onContainerUpdate(opCtx(), ident, key1, value1);
    opObserver().onContainerUpdate(opCtx(), ident, key2, value2);

    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto entryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(entryObj);

    auto entry = assertGet(OplogEntry::parse(entryObj));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 2);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 3);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);
    ASSERT_EQ(entry1Object["$v"].numberLong(), 1LL);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 3);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);
    auto entry2Value = entry2Object["v"];
    ASSERT_EQ(entry2Value.type(), BSONType::binData);
    ASSERT_EQ(entry2Value.binDataType(), BinDataType::BinDataGeneral);
    int entry2ValueBinDataLength;
    auto entry2ValueBinData = entry2Value.binData(entry2ValueBinDataLength);
    ASSERT_EQ(std::string(entry2ValueBinData, entry2ValueBinDataLength), value2);
    ASSERT_EQ(entry2Object["$v"].numberLong(), 1LL);
}

TEST_F(OpObserverTransactionTest, OnContainerInsertDeleteWithInsertDeleteUpdate) {
    TransactionParticipant::get(opCtx()).unstashTransactionResources(opCtx(), "insert");
    AutoGetCollection coll{opCtx(), nss, LockMode::MODE_IX};

    auto ident = "ident";
    int64_t key1 = 100;
    std::string key2 = "stuff";
    std::string value1 = "things";
    std::string value2 = "other things";

    opObserver().onContainerInsert(opCtx(), ident, key1, value1);
    opObserver().onContainerDelete(opCtx(), ident, key2);
    {
        std::vector<InsertStatement> insert;
        insert.emplace_back(BSON("_id" << 0));
        opObserver().onInserts(opCtx(),
                               *coll,
                               insert.begin(),
                               insert.end(),
                               {},
                               std::vector<bool>(insert.size(), false),
                               false);
    }
    {
        auto doc = BSON("_id" << 1);
        opObserver().onDelete(opCtx(),
                              *coll,
                              kUninitializedStmtId,
                              doc,
                              getDocumentKey(*coll, doc),
                              OplogDeleteEntryArgs{});
    }
    {
        auto doc = BSON("_id" << 2);
        CollectionUpdateArgs collUpdateArgs{doc};
        collUpdateArgs.criteria = doc;
        collUpdateArgs.update = BSON("a" << 2);
        opObserver().onUpdate(opCtx(), OplogUpdateEntryArgs{&collUpdateArgs, *coll});
    }

    commitUnpreparedTransaction<OpObserverImpl>(opCtx(), opObserver());

    auto entryObj = getSingleOplogEntry(opCtx());
    checkCommonFields(entryObj);

    auto entry = assertGet(OplogEntry::parse(entryObj));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kCommand);
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kApplyOps);

    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
    ASSERT_EQ(innerEntries.size(), 5);

    ASSERT_EQ(innerEntries[0].getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(innerEntries[1].getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(innerEntries[0].getEntry().getContainer(), std::string_view{ident});
    ASSERT_EQ(innerEntries[1].getEntry().getContainer(), std::string_view{ident});

    auto entry1Object = innerEntries[0].getObject();
    ASSERT_EQ(entry1Object.nFields(), 2);
    auto entry1Key = entry1Object["k"];
    ASSERT_EQ(entry1Key.type(), BSONType::numberLong);
    ASSERT_EQ(entry1Key.numberLong(), key1);
    auto entry1Value = entry1Object["v"];
    ASSERT_EQ(entry1Value.type(), BSONType::binData);
    ASSERT_EQ(entry1Value.binDataType(), BinDataType::BinDataGeneral);
    int entry1ValueBinDataLength;
    auto entry1ValueBinData = entry1Value.binData(entry1ValueBinDataLength);
    ASSERT_EQ(std::string(entry1ValueBinData, entry1ValueBinDataLength), value1);

    auto entry2Object = innerEntries[1].getObject();
    ASSERT_EQ(entry2Object.nFields(), 1);
    auto entry2Key = entry2Object["k"];
    ASSERT_EQ(entry2Key.type(), BSONType::binData);
    int entry2KeyBinDataLength;
    auto entry2KeyBinData = entry2Key.binData(entry2KeyBinDataLength);
    ASSERT_EQ(std::string(entry2KeyBinData, entry2KeyBinDataLength), key2);

    ASSERT_EQ(innerEntries[2].getOpType(), repl::OpTypeEnum::kInsert);
    ASSERT_BSONOBJ_EQ(innerEntries[2].getObject(), BSON("_id" << 0));
    ASSERT_EQ(innerEntries[3].getOpType(), repl::OpTypeEnum::kDelete);
    ASSERT_BSONOBJ_EQ(innerEntries[3].getObject(), BSON("_id" << 1));
    ASSERT_EQ(innerEntries[4].getOpType(), repl::OpTypeEnum::kUpdate);
    ASSERT_BSONOBJ_EQ(innerEntries[4].getObject(), BSON("a" << 2));
}

}  // namespace
}  // namespace mongo
