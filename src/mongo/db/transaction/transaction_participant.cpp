// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#define LOGV2_FOR_TRANSACTION(ID, DLEVEL, MESSAGE, ...) \
    LOGV2_DEBUG_OPTIONS(ID, DLEVEL, {logv2::LogComponent::kTransaction}, MESSAGE, ##__VA_ARGS__)

#include "mongo/db/transaction/transaction_participant.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/util/builder.h"
#include "mongo/db/client.h"
#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/commands.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/curop.h"
#include "mongo/db/curop_failpoint_helpers.h"
#include "mongo/db/database_name.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/internal_transactions_feature_flag_gen.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/query/write_ops/write_ops_retryability.h"
#include "mongo/db/record_id.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/local_oplog_info.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_uncommitted_changes.h"
#include "mongo/db/replication_state_transition_lock_guard.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/s/resharding/sharding_write_router.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/internal_session_pool.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/fill_locker_info.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/lock_manager/locker.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/database_holder.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry.h"
#include "mongo/db/shard_role/shard_catalog/uncommitted_catalog_updates.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/stats/server_initiated_transaction.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/record_data.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/snapshot.h"
#include "mongo/db/storage/storage_stats.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/db/transaction/retryable_writes_stats.h"
#include "mongo/db/transaction/server_transactions_metrics.h"
#include "mongo/db/transaction/session_table_manager.h"
#include "mongo/db/transaction/transaction_history_iterator.h"
#include "mongo/db/transaction/transaction_participant_gen.h"
#include "mongo/db/txn_retry_counter_too_old_info.h"
#include "mongo/db/versioning_protocol/shard_version.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/rpc/metadata/repl_set_metadata.h"
#include "mongo/s/would_change_owning_shard_exception.h"
#include "mongo/transport/session.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/log_with_sampling.h"
#include "mongo/util/net/socket_utils.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"
#include "mongo/util/tick_source.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <fstream>  // IWYU pragma: keep
#include <future>
#include <string_view>
#include <type_traits>

#include <absl/container/node_hash_set.h>
#include <absl/meta/type_traits.h>
#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo {
using namespace std::literals::string_view_literals;
namespace {

// Failpoint which will pause an operation just after allocating a point-in-time storage engine
// transaction.
MONGO_FAIL_POINT_DEFINE(hangAfterPreallocateSnapshot);

MONGO_FAIL_POINT_DEFINE(hangAfterReservingPrepareTimestamp);

MONGO_FAIL_POINT_DEFINE(hangAfterSettingPrepareStartTime);

MONGO_FAIL_POINT_DEFINE(hangBeforeReleasingTransactionOplogHole);

MONGO_FAIL_POINT_DEFINE(skipCommitTxnCheckPrepareMajorityCommitted);

MONGO_FAIL_POINT_DEFINE(restoreLocksFail);

MONGO_FAIL_POINT_DEFINE(failTransactionNoopWrite);

MONGO_FAIL_POINT_DEFINE(hangInCommitSplitPreparedTxnOnPrimary);

const auto getTransactionParticipant = Session::declareDecoration<TransactionParticipant>();

// Tracks the session yield registered by an operation. The operation that yielded a session may
// never check it back out (e.g. it was interrupted), so the yield is released when the operation is
// destroyed at the latest. A yielded session is checked in, so other operations can check it out
// and yield it too, which is why the participant counts yields rather than tracking a single one.
// The operation shares ownership of the count because it can outlive the session.
struct SessionYieldRegistration {
    ~SessionYieldRegistration() {
        release();
    }

    void release() {
        if (auto yields = std::exchange(activeYields, nullptr)) {
            yields->fetchAndSubtract(1);
        }
    }

    std::shared_ptr<Atomic<int32_t>> activeYields;
};

const auto getSessionYieldRegistration =
    OperationContext::declareDecoration<SessionYieldRegistration>();

const auto retryableWriteTransactionParticipantCatalogDecoration =
    Session::declareDecoration<RetryableWriteTransactionParticipantCatalog>();

/**
 * Returns the RetryableWriteTransactionParticipantCatalog for the given session.
 */
RetryableWriteTransactionParticipantCatalog& getRetryableWriteTransactionParticipantCatalog(
    Session* session) {
    invariant(session);
    if (const auto parentSession = session->getParentSession()) {
        return retryableWriteTransactionParticipantCatalogDecoration(parentSession);
    }
    return retryableWriteTransactionParticipantCatalogDecoration(session);
}

/**
 * Returns the RetryableWriteTransactionParticipantCatalog for the session checked out by the
 * given 'opCtx'.
 */
RetryableWriteTransactionParticipantCatalog& getRetryableWriteTransactionParticipantCatalog(
    OperationContext* opCtx) {
    auto session = OperationContextSession::get(opCtx);
    return getRetryableWriteTransactionParticipantCatalog(session);
}

// The command names that are allowed in a prepared transaction.
const StringMap<int> preparedTxnCmdAllowlist = {
    {"abortTransaction", 1}, {"commitTransaction", 1}, {"prepareTransaction", 1}};

void fassertOnRepeatedExecution(const LogicalSessionId& lsid,
                                TxnNumberAndRetryCounter txnNumberAndRetryCounter,
                                StmtId stmtId,
                                const repl::OpTime& firstOpTime,
                                const repl::OpTime& secondOpTime) {
    LOGV2_FATAL(
        40526,
        "Statement from transaction was committed twice. This indicates possible data corruption "
        "or server bug and the process will be terminated",
        "stmtId"_attr = stmtId,
        "lsid"_attr = lsid.toBSON(),
        "txnNumberAndRetryCounter"_attr = txnNumberAndRetryCounter,
        "firstCommitOpTime"_attr = firstOpTime,
        "secondCommitOpTime"_attr = secondOpTime);
}

void validateTransactionHistoryApplyOpsOplogEntry(const repl::OplogEntry& oplogEntry) {
    // Retryable-applyOps entries are not internal transactions; skip the internal-transaction
    // validations below.
    if (oplogEntry.applyOpsIsMarkedRetryable())
        return;

    uassert(5875601,
            "Found an applyOps oplog entry for retryable writes that were executed without "
            "using a retryable internal transaction",
            isInternalSessionForRetryableWrite(*oplogEntry.getSessionId()));
    uassert(5875602,
            "Found an applyOps oplog entry for retryable internal transaction with top-level "
            "'stmtId' field",
            oplogEntry.getStatementIds().empty());
}

/**
 * Runs the given 'callable' with a DBDirectClient with a no-timestamp read source, and restores
 * the original timestamp read source after returning. Used for performing a read against the
 * config.transactions collection during refresh below since snapshot reads and causal consistent
 * majority reads against are not supported in that collection.
 */
template <typename Callable>
auto performReadWithNoTimestampDBDirectClient(OperationContext* opCtx, Callable&& callable) {
    ReadSourceScope readSourceScope(opCtx, RecoveryUnit::ReadSource::kNoTimestamp);
    // ReadConcern must also be fixed for the new scope. It will get restored when exiting this.
    auto originalReadConcern =
        std::exchange(repl::ReadConcernArgs::get(opCtx), repl::ReadConcernArgs());
    ON_BLOCK_EXIT([&] { repl::ReadConcernArgs::get(opCtx) = std::move(originalReadConcern); });

    DBDirectClient client(opCtx);
    return callable(&client);
}

void rethrowPartialIndexQueryBadValueWithContext(const DBException& ex) {
    if (ex.reason().find("hint provided does not correspond to an existing index") !=
        std::string::npos) {
        uassertStatusOKWithContext(
            ex.toStatus(),
            str::stream()
                << "Failed to find partial index for "
                << NamespaceString::kSessionTransactionsTableNamespace.toStringForErrorMsg()
                << ". Please create an index directly on this replica set with the specification: "
                << MongoDSessionCatalog::getConfigTxnPartialIndexSpec() << " or drop the "
                << NamespaceString::kSessionTransactionsTableNamespace.toStringForErrorMsg()
                << " collection and step up a new primary.");
    }
}

struct ActiveTransactionHistory {
    boost::optional<SessionTxnRecord> lastTxnRecord;
    TransactionParticipant::CommittedStatementTimestampMap committedStatements;
    absl::flat_hash_set<NamespaceString> affectedNamespaces;
    Timestamp commitTimestamp;
    bool hasIncompleteHistory{false};
};

ActiveTransactionHistory fetchActiveTransactionHistory(OperationContext* opCtx,
                                                       const LogicalSessionId& lsid,
                                                       bool fetchOplogEntries) {
    // Storage engine operations require at a least global MODE_IS lock. In multi-document
    // transactions, storage opeartions require at least a global MODE_IX lock. Prevent lock
    // upgrading in the case of a multi-document transaction.
    Lock::GlobalLock lk(opCtx, opCtx->inMultiDocumentTransaction() ? MODE_IX : MODE_IS);

    ActiveTransactionHistory result;

    result.lastTxnRecord = [&]() -> boost::optional<SessionTxnRecord> {
        ReadSourceScope readSourceScope(opCtx, RecoveryUnit::ReadSource::kNoTimestamp);
        auto originalReadConcern =
            std::exchange(repl::ReadConcernArgs::get(opCtx), repl::ReadConcernArgs());
        ON_BLOCK_EXIT([&] { repl::ReadConcernArgs::get(opCtx) = std::move(originalReadConcern); });

        BSONObjBuilder bob;
        bob.append("_id", lsid.toBSON());
        auto id = bob.obj();

        BSONElement elementKey = id.firstElement();

        auto storageInterface = repl::StorageInterface::get(opCtx);
        auto swObj = storageInterface->findById(
            opCtx, NamespaceString::kSessionTransactionsTableNamespace, elementKey);
        if (!swObj.isOK()) {
            if (swObj.getStatus() == ErrorCodes::NoSuchKey ||
                swObj.getStatus() == ErrorCodes::NamespaceNotFound) {
                return boost::none;
            }

            uassertStatusOK(swObj.getStatus());
        }

        return SessionTxnRecord::parse(swObj.getValue(),
                                       IDLParserContext("parse latest txn record for session"));
    }();

    if (!result.lastTxnRecord) {
        return result;
    }

    if (auto state = result.lastTxnRecord->getState()) {
        if (!isInternalSessionForRetryableWrite(lsid) || state != DurableTxnStateEnum::kCommitted) {
            // When state is given, it must be a transaction, so we don't need to traverse the
            // history if it is not a committed transaction for retryable writes.
            return result;
        }
    }

    if (!fetchOplogEntries) {
        return result;
    }

    // Helper for registering statement ids of an oplog entry for a retryable write or a retryable
    // internal transaction.
    auto insertStmtIdsForOplogEntry = [&](const repl::OplogEntry& entry) {
        for (auto stmtId : entry.getStatementIds()) {
            uassert(5875604,
                    str::stream() << "Found an oplog entry with an invalid stmtId "
                                  << entry.toBSONForLogging(),
                    stmtId >= 0);
            const auto insertRes = result.committedStatements.emplace(
                stmtId, std::pair(entry.getOpTime(), entry.getWallClockTime()));
            if (!insertRes.second) {
                const auto& existingOpTime = insertRes.first->second.first;
                fassertOnRepeatedExecution(lsid,
                                           result.lastTxnRecord->getTxnNum(),
                                           stmtId,
                                           existingOpTime,
                                           entry.getOpTime());
            }
        }

        if (!entry.getNss().isEmpty()) {
            result.affectedNamespaces.emplace(entry.getNss());
        }
    };

    // Restore the current timestamp read source after fetching transaction history, which may
    // change our ReadSource.
    ReadSourceScope readSourceScope(
        opCtx, RecoveryUnit::ReadSource::kNoTimestamp, boost::none, /*waitForOplog=*/true);
    auto originalReadConcern =
        std::exchange(repl::ReadConcernArgs::get(opCtx), repl::ReadConcernArgs());
    ON_BLOCK_EXIT([&] { repl::ReadConcernArgs::get(opCtx) = std::move(originalReadConcern); });

    auto it = TransactionHistoryIterator(result.lastTxnRecord->getLastWriteOpTime());

    while (it.hasNext()) {
        try {
            const auto entry = it.next(opCtx);

            const auto& stmtIds = entry.getStatementIds();

            if (result.lastTxnRecord->getState() == DurableTxnStateEnum::kCommitted &&
                entry.getTimestamp() == result.lastTxnRecord->getLastWriteOpTime().getTimestamp()) {
                // This is the last oplog entry in the oplog chain for a commited transaction.
                result.commitTimestamp = uassertStatusOK(entry.extractCommitTransactionTimestamp());
            }

            if (isInternalSessionForRetryableWrite(lsid) ||
                entry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps) {
                uassert(5875605,
                        "Found an oplog entry for retryable internal transaction or applyOps with "
                        "top-level 'stmtId' field",
                        stmtIds.empty());

                if (entry.getCommandType() == repl::OplogEntry::CommandType::kCommitTransaction) {
                    continue;
                } else if (entry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps) {
                    validateTransactionHistoryApplyOpsOplogEntry(entry);

                    std::vector<repl::OplogEntry> innerEntries;
                    repl::ApplyOps::extractOperationsTo(
                        entry, entry.getEntry().toBSON(), &innerEntries);
                    for (const auto& innerEntry : innerEntries) {
                        insertStmtIdsForOplogEntry(innerEntry);
                    }
                } else {
                    MONGO_UNREACHABLE;
                }
            } else {
                // Oplog entries for retryable writes are expected to have a statement id.
                invariant(!stmtIds.empty());

                if (stmtIds.front() == kIncompleteHistoryStmtId) {
                    // Only the dead end sentinel can have this id for oplog write history
                    invariant(stmtIds.size() == 1);
                    invariant(entry.getObject2());
                    invariant(entry.getObject2()->woCompare(
                                  TransactionParticipant::kDeadEndSentinel) == 0);
                    result.hasIncompleteHistory = true;
                    continue;
                }

                insertStmtIdsForOplogEntry(entry);
            }
        } catch (const DBException& ex) {
            if (ErrorCodes::isIDLParseError(ex.code()) || ex.code() == ErrorCodes::FailedToParse ||
                ex.code() == ErrorCodes::TypeMismatch || ex.code() == ErrorCodes::BadValue) {
                LOGV2_WARNING(
                    8756300,
                    "Failed to parse oplog entry during session load.  Did a downgrade happen?",
                    "error"_attr = ex.toStatus());
                result.hasIncompleteHistory = true;
                break;
            }
            if (ex.code() == ErrorCodes::IncompleteTransactionHistory) {
                result.hasIncompleteHistory = true;
                break;
            }

            throw;
        }
    }

    return result;
}

/**
 * Returns the highest txnNumber in the given session that has corresponding internal sessions as
 * found in the config.transactions collection.
 */
TxnNumber fetchHighestTxnNumberWithInternalSessions(OperationContext* opCtx,
                                                    const LogicalSessionId& parentLsid) {
    TxnNumber highestTxnNumber = kUninitializedTxnNumber;
    try {
        performReadWithNoTimestampDBDirectClient(opCtx, [&](DBDirectClient* client) {
            FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
            findRequest.setFilter(
                BSON(SessionTxnRecord::kParentSessionIdFieldName << parentLsid.toBSON()));
            findRequest.setSort(BSON((std::string{SessionTxnRecord::kSessionIdFieldName} + "." +
                                      std::string{LogicalSessionId::kTxnNumberFieldName})
                                     << -1));
            findRequest.setProjection(BSON(SessionTxnRecord::kSessionIdFieldName << 1));
            findRequest.setLimit(1);
            findRequest.setHint(BSON("$hint" << MongoDSessionCatalog::kConfigTxnsPartialIndexName));

            auto cursor = client->find(findRequest);

            while (cursor->more()) {
                const auto doc = cursor->next();
                const auto childLsid = LogicalSessionId::parse(
                    doc.getObjectField("_id"), IDLParserContext("LogicalSessionId"));

                invariant(!cursor->more());
                // All config.transactions entries with the parentLsid field should have a txnNumber
                // in their sessionId, but users may manually modify that collection so we can't
                // assume that.
                if (childLsid.getTxnNumber().has_value()) {
                    highestTxnNumber = *childLsid.getTxnNumber();
                }
            }
        });
    } catch (const ExceptionFor<ErrorCodes::BadValue>& ex) {
        rethrowPartialIndexQueryBadValueWithContext(ex);
        throw;
    }

    return highestTxnNumber;
}

void updateSessionEntry(OperationContext* opCtx, const SessionTxnRecord& sessionTxnRecord) {
    const auto& sessionId = sessionTxnRecord.getSessionId();
    const auto doc = sessionTxnRecord.toBSON();
    const auto txnNum = sessionTxnRecord.getTxnNum();

    auto sessionIdBSON = sessionId.toBSON();
    auto toUpdateIdDoc = BSON("_id" << sessionIdBSON);

    // TODO SERVER-58243: evaluate whether this is safe or whether acquiring the lock can block.
    AllowLockAcquisitionOnTimestampedUnitOfWork allowLockAcquisition(
        shard_role_details::getLocker(opCtx));
    const auto collection = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest(NamespaceString::kSessionTransactionsTableNamespace,
                                     PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kWrite),
        MODE_IX);

    uassert(
        40527,
        str::stream() << "Unable to persist transaction state because the session transaction "
                         "collection is missing. This indicates that the "
                      << NamespaceString::kSessionTransactionsTableNamespace.toStringForErrorMsg()
                      << " collection has been manually deleted.",
        collection.exists());

    const CollectionPtr& collectionPtr = collection.getCollectionPtr();

    if (SessionTableManager::isEnabled()) {
        shard_role_details::getRecoveryUnit(opCtx)->onCommit(
            [sessionTxnRecord = sessionTxnRecord](OperationContext* opCtx,
                                                  boost::optional<Timestamp>) mutable {
                auto record = std::make_shared<const SessionTxnRecord>(std::move(sessionTxnRecord));
                if (auto existed =
                        SessionTableManager::get(opCtx->getServiceContext())->upsert(record);
                    MONGO_unlikely(existed.has_value())) {
                    LOGV2_FATAL(13991000,
                                "Session table rejected a committed primary write as stale",
                                "lsid"_attr = record->getSessionId().toBSON(),
                                "txnNum"_attr = record->getTxnNum(),
                                "new"_attr = record->getLastWriteOpTime(),
                                "existed"_attr = *existed);
                }
            });
    }

    WriteUnitOfWork wuow(opCtx);

    RecordId recordId;
    if (collectionPtr->isClustered()) {
        recordId = record_id_helpers::keyForObj(toUpdateIdDoc);
    } else {
        auto idIndex = collectionPtr->getIndexCatalog()->findIdIndex(opCtx);

        uassert(40672,
                str::stream()
                    << "Failed to fetch _id index for "
                    << NamespaceString::kSessionTransactionsTableNamespace.toStringForErrorMsg(),
                idIndex);

        auto indexAccess = idIndex->accessMethod()->asSortedData();
        // Since we are looking up a key inside the _id index, create a key object consisting of
        // only the _id field.
        recordId = indexAccess->findSingle(opCtx,
                                           *shard_role_details::getRecoveryUnit(opCtx),
                                           collectionPtr,
                                           idIndex,
                                           toUpdateIdDoc);
    }

    RecordData originalRecordData;
    if (!collection.getCollectionPtr()->getRecordStore()->findRecord(
            opCtx, *shard_role_details::getRecoveryUnit(opCtx), recordId, &originalRecordData)) {
        // Upsert case.
        auto status = collection_internal::insertDocument(
            opCtx, collectionPtr, InsertStatement(doc), nullptr, false);

        if (status == ErrorCodes::DuplicateKey) {
            throwWriteConflictException(
                str::stream() << "Updating session entry failed with duplicate key, session "sv
                              << sessionId << ", transaction "sv << txnNum);
        }

        uassertStatusOK(status);
        wuow.commit();
        return;
    }

    auto originalDoc = originalRecordData.releaseToBson();

    const auto parentLsidFieldName = SessionTxnRecord::kParentSessionIdFieldName;
    uassert(
        5875700,
        str::stream() << "Cannot modify the '" << parentLsidFieldName << "' field of "
                      << NamespaceString::kSessionTransactionsTableNamespace.toStringForErrorMsg()
                      << " entries",
        doc.getObjectField(parentLsidFieldName)
                .woCompare(originalDoc.getObjectField(parentLsidFieldName)) == 0);

    // The sessions collection has two indexes: {_id: 1} and
    // {parentLsid: 1, _id.txnNumber: 1, _id: 1}, and none of the fields are mutable.
    // Use the storage engine API directly to bypass the OpObservers which only apply to replicated
    // collections.
    uassertStatusOK(
        collectionPtr->getRecordStore()->updateRecord(opCtx,
                                                      *shard_role_details::getRecoveryUnit(opCtx),
                                                      recordId,
                                                      doc.objdata(),
                                                      doc.objsize()));

    wuow.commit();
}

// Failpoint which allows different failure actions to happen after each write. Supports the
// parameters below, which can be combined with each other (unless explicitly disallowed):
//
// closeConnection (bool, default = true): Closes the connection on which the write was executed.
// failBeforeCommitExceptionCode (int, default = not specified): If set, the specified exception
//      code will be thrown, which will cause the write to not commit; if not specified, the write
//      will be allowed to commit.
MONGO_FAIL_POINT_DEFINE(onPrimaryTransactionalWrite);

}  // namespace

const BSONObj TransactionParticipant::kDeadEndSentinel(BSON("$incompleteOplogHistory" << 1));

void allocateSnapshotWithConsistentCatalog(
    OperationContext* opCtx, const RecoveryUnit::OpenSnapshotOptions& openSnapshotOptions) {
    auto catalog = CollectionCatalog::get(opCtx);
    while (true) {
        shard_role_details::getRecoveryUnit(opCtx)->preallocateSnapshot(openSnapshotOptions);
        auto after = CollectionCatalog::get(opCtx);
        if (catalog == after) {
            // Catalog did not change, break out of the retry loop and use this instance
            break;
        }
        // Catalog change detected, reallocate the snapshot and try again.
        shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
        catalog = std::move(after);
    }
    CollectionCatalog::stash(opCtx, std::move(catalog));
}

TransactionParticipant::TransactionParticipant() = default;

TransactionParticipant::~TransactionParticipant() {
    // invariant(!_o.txnState.isInProgress());
}

TransactionParticipant::Observer::Observer(const ObservableSession& osession)
    : Observer(&getTransactionParticipant(osession.get())) {}

TransactionParticipant::Participant::Participant(OperationContext* opCtx)
    : Observer([opCtx]() -> TransactionParticipant* {
          if (auto session = OperationContextSession::get(opCtx)) {
              return &getTransactionParticipant(session);
          }
          return nullptr;
      }()) {}

TransactionParticipant::Participant::Participant(OperationContext* opCtx, Session* session)
    : Observer([opCtx, session]() -> TransactionParticipant* {
          invariant(session);

          auto checkedOutSession = OperationContextSession::get(opCtx);
          uassert(6202000,
                  str::stream() << "Cannot get the transaction participant for the session "
                                << session->getSessionId()
                                << " without having it or its parent checked out",
                  checkedOutSession &&
                      (castToParentSessionId(checkedOutSession->getSessionId()) ==
                       castToParentSessionId(session->getSessionId())));
          return &getTransactionParticipant(session);
      }()) {}

TransactionParticipant::Participant::Participant(const SessionToKill& session)
    : Observer(&getTransactionParticipant(session.get())) {}

void TransactionParticipant::performNoopWrite(OperationContext* opCtx, std::string_view msg) {
    const auto replCoord = repl::ReplicationCoordinator::get(opCtx);

    // The locker must not have a max lock timeout when this noop write is performed, since if it
    // threw LockTimeout, this would be treated as a TransientTransactionError, which would indicate
    // it's safe to retry the entire transaction. We cannot know it is safe to attach
    // TransientTransactionError until the noop write has been performed and the writeConcern has
    // been satisfied.
    invariant(!shard_role_details::getLocker(opCtx)->hasMaxLockTimeout());

    // Simulate an operation timeout and fail the noop write if the fail point is enabled. This is
    // to test that NoSuchTransaction error is not considered transient if the noop write cannot
    // occur.
    if (MONGO_unlikely(failTransactionNoopWrite.shouldFail())) {
        uasserted(ErrorCodes::MaxTimeMSExpired, "failTransactionNoopWrite fail point enabled");
    }

    {
        AutoGetOplogFastPath oplogWrite(opCtx, OplogAccessMode::kWrite);
        uassert(ErrorCodes::NotWritablePrimary,
                fmt::format("Not primary when performing noop write for {}", msg),
                replCoord->canAcceptWritesForDatabase(opCtx, DatabaseName::kAdmin));

        writeConflictRetry(
            opCtx, "performNoopWrite", NamespaceString::kRsOplogNamespace, [&opCtx, &msg] {
                WriteUnitOfWork wuow(opCtx);
                opCtx->getClient()->getServiceContext()->getOpObserver()->onOpMessage(
                    opCtx, BSON("msg" << msg));
                wuow.commit();
            });
    }
}

StorageEngine::OldestActiveTransactionTimestampResult
TransactionParticipant::getOldestActiveTimestamp(Timestamp stableTimestamp) {
    // Read from config.transactions at the stable timestamp for the oldest active transaction
    // timestamp. Use a short timeout: another thread might have the global lock e.g. to shut down
    // the server, and it both blocks this thread from querying config.transactions and waits for
    // this thread to terminate.
    auto client = getGlobalServiceContext()->getService()->makeClient("OldestActiveTxnTimestamp");

    AlternativeClientRegion acr(client);

    try {
        auto opCtx = cc().makeOperationContext();
        // Precise checkpoints include prepared transactions, so we no longer need the prepared
        // oplog entries to rebuild transactions.
        bool includePreparedTransactions =
            !rss::ReplicatedStorageService::get(opCtx->getServiceContext())
                 .getPersistenceProvider()
                 .supportsPreservingPreparedTxnInPreciseCheckpoints();
        opCtx->setAlwaysInterruptAtStepDownOrUp_UNSAFE();

        if (!stableTimestamp.isNull()) {
            shard_role_details::getRecoveryUnit(opCtx.get())
                ->setTimestampReadSource(RecoveryUnit::ReadSource::kProvided, stableTimestamp);
        }

        const auto deadline = Date_t::now() + Milliseconds(100);

        auto collectionAcquisition = acquireCollectionMaybeLockFree(
            opCtx.get(),
            CollectionAcquisitionRequest(NamespaceString::kSessionTransactionsTableNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx.get()),
                                         AcquisitionPrerequisites::kRead,
                                         deadline));

        if (!collectionAcquisition.exists()) {
            return boost::none;
        }
        auto exec = InternalPlanner::collectionScan(opCtx.get(),
                                                    collectionAcquisition,
                                                    PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY,
                                                    InternalPlanner::Direction::FORWARD);

        BSONObj doc;
        boost::optional<Timestamp> oldestTxnTimestamp;
        while (exec->getNext(&doc, nullptr) == PlanExecutor::ADVANCED) {
            auto txnRecord =
                SessionTxnRecord::parse(doc, IDLParserContext("parse oldest active txn record"));
            if (!(txnRecord.getState() == DurableTxnStateEnum::kPrepared &&
                  includePreparedTransactions) &&
                txnRecord.getState() != DurableTxnStateEnum::kInProgress) {
                continue;
            }
            // A prepared transaction must have a start timestamp.
            invariant(txnRecord.getStartOpTime());
            auto ts = txnRecord.getStartOpTime()->getTimestamp();
            if (!oldestTxnTimestamp || ts < oldestTxnTimestamp.value()) {
                oldestTxnTimestamp = ts;
            }
        }
        return oldestTxnTimestamp;
    } catch (const DBException&) {
        return exceptionToStatus();
    }
}

boost::optional<TxnNumber> TransactionParticipant::Observer::getClientTxnNumber(
    const TxnNumberAndRetryCounter& txnNumberAndRetryCounter) const {
    if (_isInternalSessionForNonRetryableWrite()) {
        return boost::none;
    } else if (_isInternalSessionForRetryableWrite()) {
        invariant(_sessionId().getTxnNumber());
        return _sessionId().getTxnNumber();
    }
    return {txnNumberAndRetryCounter.getTxnNumber()};
}

Session* TransactionParticipant::Observer::_session() const {
    return getTransactionParticipant.owner(_tp);
}

const LogicalSessionId& TransactionParticipant::Observer::_sessionId() const {
    return _session()->getSessionId();
}

bool TransactionParticipant::Observer::_isInternalSession() const {
    return isChildSession(_sessionId());
}

bool TransactionParticipant::Observer::_isInternalSessionForRetryableWrite() const {
    return isInternalSessionForRetryableWrite(_sessionId());
}

bool TransactionParticipant::Observer::_isInternalSessionForNonRetryableWrite() const {
    return isInternalSessionForNonRetryableWrite(_sessionId());
}

boost::optional<TxnNumber> TransactionParticipant::Observer::_activeRetryableWriteTxnNumber()
    const {
    if (_isInternalSessionForNonRetryableWrite()) {
        return boost::none;
    }

    if (_isInternalSessionForRetryableWrite()) {
        return *_sessionId().getTxnNumber();
    }

    invariant(!_isInternalSession());
    if (o().txnState.isInRetryableWriteMode()) {
        const auto txnNumber = o().activeTxnNumberAndRetryCounter.getTxnNumber();
        return txnNumber != kUninitializedTxnNumber ? boost::make_optional(txnNumber) : boost::none;
    }
    return boost::none;
}

void TransactionParticipant::Participant::_uassertNoConflictingInternalTransactionForRetryableWrite(
    OperationContext* opCtx, const TxnNumberAndRetryCounter& txnNumberAndRetryCounter) {
    auto clientTxnNumber = getClientTxnNumber(txnNumberAndRetryCounter);
    if (!clientTxnNumber) {
        // This must be a non-retryable child session transaction so there can't be a conflict.
        return;
    }

    auto& retryableWriteTxnParticipantCatalog =
        getRetryableWriteTransactionParticipantCatalog(opCtx);
    retryableWriteTxnParticipantCatalog.checkForConflictingInternalTransactions(
        opCtx, *clientTxnNumber, txnNumberAndRetryCounter);
}

bool TransactionParticipant::Participant::_verifyCanBeginMultiDocumentTransaction(
    OperationContext* opCtx, const TxnNumberAndRetryCounter& txnNumberAndRetryCounter) {
    if (txnNumberAndRetryCounter.getTxnNumber() ==
        o().activeTxnNumberAndRetryCounter.getTxnNumber()) {
        if (txnNumberAndRetryCounter.getTxnRetryCounter() <
            o().activeTxnNumberAndRetryCounter.getTxnRetryCounter()) {
            uasserted(
                TxnRetryCounterTooOldInfo(*o().activeTxnNumberAndRetryCounter.getTxnRetryCounter()),
                str::stream() << "Cannot start a transaction at given transaction number "
                              << txnNumberAndRetryCounter.getTxnNumber() << " on session "
                              << _sessionId() << " using txnRetryCounter "
                              << txnNumberAndRetryCounter.getTxnRetryCounter()
                              << " because it has already been restarted using a "
                              << "higher txnRetryCounter "
                              << o().activeTxnNumberAndRetryCounter.getTxnRetryCounter());
        } else if (txnNumberAndRetryCounter.getTxnRetryCounter() ==
                       o().activeTxnNumberAndRetryCounter.getTxnRetryCounter() ||
                   o().activeTxnNumberAndRetryCounter.getTxnRetryCounter() ==
                       kUninitializedTxnRetryCounter) {
            if (_isInternalSessionForRetryableWrite() &&
                o().txnState.isInSet(TransactionState::kCommitted)) {
                // This is a retry of a committed internal transaction for retryable writes so
                // skip resetting the state and updating the metrics.
                return true;
            }
        } else {
            const auto restartableStates = TransactionState::kNone | TransactionState::kInProgress |
                TransactionState::kAbortedWithoutPrepare | TransactionState::kAbortedWithPrepare;
            uassert(ErrorCodes::IllegalOperation,
                    str::stream() << "Cannot restart transaction "
                                  << txnNumberAndRetryCounter.getTxnNumber()
                                  << " using txnRetryCounter "
                                  << txnNumberAndRetryCounter.getTxnRetryCounter()
                                  << " because it is already in state " << o().txnState
                                  << " with txnRetryCounter "
                                  << o().activeTxnNumberAndRetryCounter.getTxnRetryCounter(),
                    o().txnState.isInSet(restartableStates));
        }
    } else {
        invariant(txnNumberAndRetryCounter.getTxnNumber() >
                  o().activeTxnNumberAndRetryCounter.getTxnNumber());
    }

    _uassertNoConflictingInternalTransactionForRetryableWrite(opCtx, txnNumberAndRetryCounter);
    return false;
}

bool TransactionParticipant::Participant::_shouldRestartTransactionOnReuseActiveTxnNumber(
    OperationContext* opCtx,
    TransactionActions action,
    const TxnNumberAndRetryCounter& txnNumberAndRetryCounter) {
    // We should never restart on kContinue
    if (action == TransactionActions::kContinue)
        return false;

    // We should only call this function if the request is attempting to reuse the active txnNumber
    // and retryCounter
    invariant(txnNumberAndRetryCounter.getTxnNumber() ==
                  o().activeTxnNumberAndRetryCounter.getTxnNumber(),
              str::stream() << "active transaction number: "
                            << o().activeTxnNumberAndRetryCounter.getTxnNumber()
                            << ", transaction number: " << txnNumberAndRetryCounter.getTxnNumber());
    invariant(txnNumberAndRetryCounter.getTxnRetryCounter() ==
                      o().activeTxnNumberAndRetryCounter.getTxnRetryCounter() ||
                  o().activeTxnNumberAndRetryCounter.getTxnRetryCounter() ==
                      kUninitializedTxnRetryCounter,
              str::stream() << "active transaction retry counter: "
                            << o().activeTxnNumberAndRetryCounter.getTxnRetryCounter()
                            << ", transaction retry counter: "
                            << txnNumberAndRetryCounter.getTxnRetryCounter());

    if (serverGlobalParams.clusterRole.has(ClusterRole::None)) {
        // Servers in a sharded cluster can start a new transaction at the active transaction
        // number to allow internal retries by routers on re-targeting errors, like
        // StaleShard/DatabaseVersion or SnapshotTooOld.
        uassert(ErrorCodes::ConflictingOperationInProgress,
                "Only servers in a sharded cluster can start a new transaction at the active "
                "transaction number",
                action != TransactionActions::kStart &&
                    action != TransactionActions::kStartOrContinue);

        return false;
    }

    if (o().txnState.isInSet(TransactionState::kNone)) {
        const auto& retryableWriteTxnParticipantCatalog =
            getRetryableWriteTransactionParticipantCatalog(opCtx);
        invariant(retryableWriteTxnParticipantCatalog.isValid());

        for (const auto& it : retryableWriteTxnParticipantCatalog.getParticipants()) {
            const auto& txnParticipant = it.second;

            if (txnParticipant._sessionId() == _sessionId()) {
                continue;
            }

            invariant(txnParticipant._isInternalSessionForRetryableWrite());
            uassert(
                6202002,
                str::stream() << "Cannot start transaction with session id " << _sessionId()
                              << " and transaction number "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber()
                              << " because a retryable write with the same transaction number"
                              << " is being executed in a retryable internal transaction "
                              << " with session id " << txnParticipant._sessionId()
                              << " and transaction number "
                              << txnParticipant.getActiveTxnNumberAndRetryCounter().getTxnNumber()
                              << " in state " << txnParticipant.o().txnState,
                txnParticipant.transactionIsAbortedWithoutPrepare());
        }
        LOGV2_DEBUG(
            11362500,
            3,
            "Restarting transaction and reusing active txnNumber because transaction state is "
            "None.",
            "sessionId"_attr = _sessionId(),
            "txnNumber"_attr = o().activeTxnNumberAndRetryCounter.getTxnNumber());
        return true;
    } else if (o().txnState.isInSet(TransactionState::kAbortedWithoutPrepare)) {
        // Only startTransaction (kStart) may restart an aborted transaction in place. A
        // startOrContinueTransaction (sub-router) must not: it would silently drop the prior
        // attempt's writes, and could resurrect a participant that coordinateCommitTransaction
        // recovery already aborted. NoSuchTransaction carries TransientTransactionError, so the
        // whole transaction retries at a new txnNumber.
        uassert(ErrorCodes::NoSuchTransaction,
                str::stream() << "Cannot restart transaction "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber() << " on session "
                              << _sessionId()
                              << " because it was aborted and only startTransaction may restart it",
                action == TransactionActions::kStart);
        LOGV2_DEBUG(
            11362501,
            3,
            "Restarting transaction and reusing active txnNumber because transaction was aborted "
            "and not part of a two phase transaction.",
            "sessionId"_attr = _sessionId(),
            "txnNumber"_attr = o().activeTxnNumberAndRetryCounter.getTxnNumber());
        return true;
    } else if (_isInternalSessionForRetryableWrite() &&
               o().txnState.isInSet(TransactionState::kCommitted)) {
        // We won't actually restart the transaction, we'll early return later on and skip resetting
        // any state and metrics
        LOGV2_DEBUG(
            11362502,
            3,
            "Restarting transaction and reusing active txnNumber because transaction participant "
            "is in retryable write mode and TransactionState is Committed.",
            "sessionId"_attr = _sessionId(),
            "txnNumber"_attr = o().activeTxnNumberAndRetryCounter.getTxnNumber());
        return true;
    } else {
        uassert(
            50911,
            str::stream() << "Cannot start a transaction with session id " << _sessionId()
                          << " and transaction number "
                          << o().activeTxnNumberAndRetryCounter.toBSON()
                          << " because a transaction with the same transaction number is in state "
                          << o().txnState,
            action != TransactionActions::kStart);

        return false;
    }
}

void TransactionParticipant::Participant::_beginOrContinueRetryableWrite(
    OperationContext* opCtx, const TxnNumberAndRetryCounter& txnNumberAndRetryCounter) {
    invariant(!txnNumberAndRetryCounter.getTxnRetryCounter());

    _uassertNoConflictingInternalTransactionForRetryableWrite(opCtx, txnNumberAndRetryCounter);

    if (txnNumberAndRetryCounter.getTxnNumber() >
        o().activeTxnNumberAndRetryCounter.getTxnNumber()) {
        // New retryable write.
        _setNewTxnNumberAndRetryCounter(
            opCtx, {txnNumberAndRetryCounter.getTxnNumber(), kUninitializedTxnRetryCounter});
        p().autoCommit = boost::none;

        auto& retryableWriteTxnParticipantCatalog =
            getRetryableWriteTransactionParticipantCatalog(opCtx);
        retryableWriteTxnParticipantCatalog.addParticipant(*this);
    } else {
        // Retrying a retryable write.

        // If this retryable write's transaction id has been converted to a transaction, and that
        // transaction is in prepare, wait for it to exit prepare before throwing
        // IncompleteTransactionHistory so the error response's operationTime is inclusive of the
        // transaction's 2PC decision, guaranteeing causally consistent sessions will always read
        // the transaction's writes.
        uassert(ErrorCodes::PreparedTransactionInProgress,
                "Retryable write that has been converted to a transaction is in prepare",
                !o().txnState.isInSet(TransactionState::kPrepared));

        uassert(ErrorCodes::IncompleteTransactionHistory,
                "Cannot retry a retryable write that has been converted into a transaction",
                o().txnState.isInRetryableWriteMode());
        invariant(p().autoCommit == boost::none);
    }
}

void TransactionParticipant::Participant::_continueMultiDocumentTransaction(
    OperationContext* opCtx,
    const TxnNumberAndRetryCounter& txnNumberAndRetryCounter,
    TransactionActions action,
    const boost::optional<TransactionRuntimeContext>& transactionRuntimeContext) {
    uassert(ErrorCodes::NoSuchTransaction,
            str::stream()
                << "Given transaction number " << txnNumberAndRetryCounter.getTxnNumber()
                << " on session " << _sessionId() << " using txnRetryCounter "
                << txnNumberAndRetryCounter.getTxnRetryCounter()
                << " does not match any in-progress transactions. The active transaction number is "
                << o().activeTxnNumberAndRetryCounter.getTxnNumber(),
            txnNumberAndRetryCounter.getTxnNumber() ==
                    o().activeTxnNumberAndRetryCounter.getTxnNumber() &&
                !o().txnState.isInRetryableWriteMode());

    uassert(TxnRetryCounterTooOldInfo(*o().activeTxnNumberAndRetryCounter.getTxnRetryCounter()),
            str::stream() << "Cannot continue transaction "
                          << txnNumberAndRetryCounter.getTxnNumber() << " on session "
                          << _sessionId() << " using txnRetryCounter "
                          << txnNumberAndRetryCounter.getTxnRetryCounter()
                          << " because it has already been restarted using a higher"
                          << " txnRetryCounter "
                          << o().activeTxnNumberAndRetryCounter.getTxnRetryCounter(),
            txnNumberAndRetryCounter.getTxnRetryCounter() >=
                o().activeTxnNumberAndRetryCounter.getTxnRetryCounter());
    uassert(ErrorCodes::IllegalOperation,
            str::stream() << "Cannot continue transaction "
                          << txnNumberAndRetryCounter.getTxnNumber() << " on session "
                          << _sessionId() << " using txnNumberAndRetryCounter.getTxnRetryCounter() "
                          << txnNumberAndRetryCounter.getTxnRetryCounter()
                          << " because it is currently in state " << o().txnState
                          << " with txnRetryCounter "
                          << o().activeTxnNumberAndRetryCounter.getTxnRetryCounter(),
            txnNumberAndRetryCounter.getTxnRetryCounter() ==
                o().activeTxnNumberAndRetryCounter.getTxnRetryCounter());

    if (o().txnState.isInProgress() && !o().txnResourceStash) {
        // This indicates that the first command in the transaction failed but did not implicitly
        // abort the transaction. It is not safe to continue the transaction, in particular because
        // we have not saved the readConcern from the first statement of the transaction. Mark the
        // transaction as active here, since _abortTransactionOnSession() will assume we are
        // aborting an active transaction since there are no stashed resources.
        {
            std::lock_guard<Client> lk(*opCtx->getClient());
            o(lk).transactionMetricsObserver.onUnstash(
                opCtx,
                ServerTransactionsMetrics::get(opCtx->getServiceContext()),
                opCtx->getServiceContext()->getTickSource());
        }
        _abortTransactionOnSession(opCtx);

        uasserted(
            ErrorCodes::NoSuchTransaction,
            str::stream()
                << "Transaction with " << txnNumberAndRetryCounter.toBSON()
                << " has been aborted because an earlier command in this transaction failed.");
    }

    // A shard acting as a transaction router will generally include readConcern in the request, as
    // the shard cannot know whether this shard is already a participant in the transaction. The
    // readConcern sent must match the readConcern this shard has for the transaction.
    if (action == TransactionParticipant::TransactionActions::kStartOrContinue &&
        o().txnResourceStash) {
        uassert(ErrorCodes::IllegalOperation,
                str::stream() << "Cannot continue transaction "
                              << txnNumberAndRetryCounter.getTxnNumber() << " on session "
                              << _sessionId() << " because readConcern  "
                              << repl::ReadConcernArgs::get(opCtx).toString()
                              << " does not match the existing readConcern for the transaction  "
                              << o().txnResourceStash->getReadConcernArgs().toString(),
                o().txnResourceStash->getReadConcernArgs().getLevel() ==
                        repl::ReadConcernArgs::get(opCtx).getLevel() &&
                    o().txnResourceStash->getReadConcernArgs().getArgsAfterClusterTime() ==
                        repl::ReadConcernArgs::get(opCtx).getArgsAfterClusterTime() &&
                    o().txnResourceStash->getReadConcernArgs().getArgsAtClusterTime() ==
                        repl::ReadConcernArgs::get(opCtx).getArgsAtClusterTime());
    }

    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        if (o(lk).transactionRuntimeContext.has_value() &&
            o(lk).transactionRuntimeContext->getPlacementConflictTime().has_value() &&
            transactionRuntimeContext.has_value()) {
            tassert(
                9758703,
                str::stream()
                    << "placementConflictTime must not change during the lifetime of "
                       "the transaction. "
                    << "Expected "
                    << o(lk).transactionRuntimeContext->getPlacementConflictTime()->asTimestamp()
                    << ", got "
                    << (transactionRuntimeContext->getPlacementConflictTime()
                            ? transactionRuntimeContext->getPlacementConflictTime()
                                  ->asTimestamp()
                                  .toString()
                            : "null"),
                o(lk).transactionRuntimeContext->getPlacementConflictTime() ==
                    transactionRuntimeContext->getPlacementConflictTime());
        }
        if (transactionRuntimeContext.has_value()) {
            o(lk).transactionRuntimeContext = transactionRuntimeContext;
        }
    }
}

void TransactionParticipant::Participant::_beginMultiDocumentTransaction(
    OperationContext* opCtx,
    const TxnNumberAndRetryCounter& txnNumberAndRetryCounter,
    const boost::optional<TransactionRuntimeContext>& transactionRuntimeContext,
    const boost::optional<bool> isServerInitiatedTransaction) {
    auto limit = gMaxConcurrentMultiDocumentTransactions.load();
    if (limit > 0 && !isProcessInternalClient(*opCtx->getClient())) {
        auto currentOpen =
            ServerTransactionsMetrics::get(opCtx->getServiceContext())->getCurrentOpen();
        uassert(ErrorCodes::TooManyOpenTransactions,
                str::stream() << "cannot start a new multi-document transaction; there are already "
                              << currentOpen
                              << " open transactions, which meets or exceeds the limit of "
                              << limit,
                currentOpen < static_cast<decltype(currentOpen)>(limit));
    }

    // Aborts any in-progress txns.
    _setNewTxnNumberAndRetryCounter(opCtx, txnNumberAndRetryCounter);
    p().autoCommit = false;

    auto& retryableWriteTxnParticipantCatalog =
        getRetryableWriteTransactionParticipantCatalog(opCtx);
    if (_isInternalSessionForRetryableWrite()) {
        retryableWriteTxnParticipantCatalog.addParticipant(*this);
    } else if (!_isInternalSessionForNonRetryableWrite()) {
        // Don't reset the RetryableWriteTransactionParticipantCatalog upon starting an internal
        // transaction for a non-retryable write since the transaction is unrelated to the
        // retryable write or transaction in the original session that the write runs in. In
        // addition, it is incorrect to clear the transaction history in the original session since
        // the history should be kept until there is a retryable write or transaction with a higher
        // txnNumber.
        retryableWriteTxnParticipantCatalog.reset();
    }

    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).txnState.transitionTo(TransactionState::kInProgress);
        // Start tracking various transactions metrics.
        //
        // We measure the start time in both microsecond and millisecond resolution. The TickSource
        // provides microsecond resolution to record the duration of the transaction. The start
        // "wall clock" time can be considered an approximation to the microsecond measurement.
        auto now = opCtx->getServiceContext()->getPreciseClockSource()->now();
        auto tickSource = opCtx->getServiceContext()->getTickSource();

        o(lk).transactionExpireDate = now + Seconds(gTransactionLifetimeLimitSeconds.load());

        bool isServerInitiatedTransactionResolved =
            isServerInitiatedTransaction.value_or(!opCtx->getClient()->session());

        o(lk).transactionMetricsObserver.onStart(
            ServerTransactionsMetrics::get(opCtx->getServiceContext()),
            *p().autoCommit,
            tickSource,
            now,
            *o().transactionExpireDate,
            isServerInitiatedTransactionResolved);
        o(lk).readConcernArgs = repl::ReadConcernArgs::get(opCtx);

        if (o(lk).transactionRuntimeContext.has_value() &&
            o(lk).transactionRuntimeContext->getPlacementConflictTime().has_value() &&
            transactionRuntimeContext.has_value()) {
            tassert(
                9758704,
                str::stream()
                    << "placementConflictTime must not change during the lifetime of "
                       "the transaction. "
                    << "Expected "
                    << o(lk).transactionRuntimeContext->getPlacementConflictTime()->asTimestamp()
                    << ", got "
                    << (transactionRuntimeContext->getPlacementConflictTime()
                            ? transactionRuntimeContext->getPlacementConflictTime()
                                  ->asTimestamp()
                                  .toString()
                            : "null"),
                o(lk).transactionRuntimeContext->getPlacementConflictTime() ==
                    transactionRuntimeContext->getPlacementConflictTime());
        }
        if (transactionRuntimeContext.has_value()) {
            o(lk).transactionRuntimeContext = transactionRuntimeContext;
        }

        invariant(p().transactionOperations.getExpectAvailable().isEmpty());
    }
}

void TransactionParticipant::Participant::beginOrContinue(
    OperationContext* opCtx,
    TxnNumberAndRetryCounter txnNumberAndRetryCounter,
    boost::optional<bool> autocommit,
    TransactionActions action,
    const boost::optional<TransactionRuntimeContext>& transactionRuntimeContext,
    const boost::optional<bool> isServerInitiatedTransaction) {
    opCtx->setActiveTransactionParticipant();

    // Save this participant's classification of the transaction so we can forward it in case this
    // shard goes on to act as a sub-router.
    ScopeGuard saveClassification([&] {
        if (transactionIsOpen()) {
            participantIsInServerInitiatedTransaction(opCtx) = this->isServerInitiatedTransaction();
        }
    });

    if (_isInternalSessionForRetryableWrite()) {
        auto parentTxnParticipant =
            TransactionParticipant::get(opCtx, _session()->getParentSession());
        parentTxnParticipant.beginOrContinue(opCtx,
                                             {*_sessionId().getTxnNumber(), boost::none},
                                             boost::none,
                                             TransactionActions::kNone,
                                             transactionRuntimeContext);
    }

    // Make sure we are still a primary. We need to hold on to the RSTL through the end of this
    // method, as we otherwise risk stepping down in the interim and incorrectly updating the
    // transaction number, which can abort active transactions.
    boost::optional<rss::consensus::IntentGuard> txnGuard;
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        uassert(ErrorCodes::NotWritablePrimary,
                "Not primary so we cannot begin or continue a transaction",
                rss::consensus::IntentRegistry::get(opCtx->getServiceContext())
                        .canDeclareIntent(rss::consensus::IntentRegistry::Intent::Write, opCtx) ||
                    !opCtx->writesAreReplicated());
        txnGuard.emplace(rss::consensus::IntentRegistry::Intent::BlockingWrite, opCtx);
    }
    repl::ReplicationStateTransitionLockGuard rstl(opCtx, MODE_IX);

    if (opCtx->writesAreReplicated()) {
        auto replCoord = repl::ReplicationCoordinator::get(opCtx);
        uassert(ErrorCodes::NotWritablePrimary,
                "Not primary so we cannot begin or continue a transaction",
                replCoord->canAcceptWritesForDatabase(opCtx, DatabaseName::kAdmin));
        // Disallow multi-statement transactions on shard servers that have
        // writeConcernMajorityJournalDefault=false unless enableTestCommands=true. But allow
        // retryable writes (autocommit == boost::none).
        const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
        uassert(ErrorCodes::OperationNotSupportedInTransaction,
                "Transactions are not allowed on shard servers when "
                "writeConcernMajorityJournalDefault=false",
                provider.settingsProvideMajorityWriteJournalDurability(
                    replCoord->getWriteConcernMajorityShouldJournal()) ||
                    !serverGlobalParams.clusterRole.has(ClusterRole::ShardServer) || !autocommit ||
                    getTestCommandsEnabled());
    }

    if (txnNumberAndRetryCounter.getTxnNumber() <
        o().activeTxnNumberAndRetryCounter.getTxnNumber()) {
        const std::string currOperation =
            o().txnState.isInRetryableWriteMode() ? "retryable write" : "transaction";
        if (!autocommit) {
            uasserted(ErrorCodes::TransactionTooOld,
                      str::stream()
                          << "Retryable write with txnNumber "
                          << txnNumberAndRetryCounter.getTxnNumber() << " is prohibited on session "
                          << _sessionId() << " because a newer " << currOperation
                          << " with txnNumber " << o().activeTxnNumberAndRetryCounter.getTxnNumber()
                          << " has already started on this session.");
        } else {
            uasserted(ErrorCodes::TransactionTooOld,
                      str::stream()
                          << "Cannot start transaction with " << txnNumberAndRetryCounter.toBSON()
                          << " on session " << _sessionId() << " because a newer " << currOperation
                          << " with txnNumberAndRetryCounter "
                          << o().activeTxnNumberAndRetryCounter.toBSON()
                          << " has already started on this session.");
        }
    }

    // Requests without an autocommit field are interpreted as retryable writes. They cannot specify
    // startTransaction, which is verified earlier when parsing the request.
    if (!autocommit) {
        invariant(action == TransactionActions::kNone);
        invariant(!txnNumberAndRetryCounter.getTxnRetryCounter(),
                  "Cannot specify a txnRetryCounter for retryable write");
        _beginOrContinueRetryableWrite(opCtx, txnNumberAndRetryCounter);
        return;
    }

    // Attempt to continue a multi-statement transaction. In this case, it is required that
    // autocommit be given as an argument on the request, and currently it can only be false, which
    // is verified earlier when parsing the request.
    invariant(*autocommit == false);
    invariant(action != TransactionActions::kNone);
    invariant(opCtx->inMultiDocumentTransaction());
    if (txnNumberAndRetryCounter.getTxnRetryCounter()) {
        uassert(ErrorCodes::InvalidOptions,
                "txnRetryCounter is only supported in sharded clusters",
                !serverGlobalParams.clusterRole.has(ClusterRole::None));
        invariant(*txnNumberAndRetryCounter.getTxnRetryCounter() >= 0,
                  "Cannot specify a negative txnRetryCounter");
    } else {
        txnNumberAndRetryCounter.setTxnRetryCounter(0);
    }

    // If the request contained startTransaction, we should always choose to start the transaction.
    // If the request contained startOrContinueTransaction, we should always choose to start the
    // transaction unless the txnNumber and retryCounter are equal to the active txnNumber and
    // retryCounter. In this case, we must decide whether we should start or continue the
    // transaction depending on the active transaction state.
    bool startTransaction =
        action == TransactionActions::kStart || action == TransactionActions::kStartOrContinue;
    if (txnNumberAndRetryCounter.getTxnNumber() ==
            o().activeTxnNumberAndRetryCounter.getTxnNumber() &&
        (txnNumberAndRetryCounter.getTxnRetryCounter() ==
             o().activeTxnNumberAndRetryCounter.getTxnRetryCounter() ||
         o().activeTxnNumberAndRetryCounter.getTxnRetryCounter() ==
             kUninitializedTxnRetryCounter)) {
        startTransaction = _shouldRestartTransactionOnReuseActiveTxnNumber(
            opCtx, action, txnNumberAndRetryCounter);

        if (action == TransactionActions::kStart) {
            // If a caller passed kStart, we should always choose to start the transaction
            invariant(startTransaction);
        }
    }

    if (!startTransaction) {
        invariant(action == TransactionActions::kContinue ||
                  action == TransactionActions::kStartOrContinue);
        _continueMultiDocumentTransaction(
            opCtx, txnNumberAndRetryCounter, action, transactionRuntimeContext);
        return;
    }

    auto isRetry = _verifyCanBeginMultiDocumentTransaction(opCtx, txnNumberAndRetryCounter);
    if (isRetry) {
        // This is a retry for the active transaction, so we don't throw, and we also don't need to
        // start the transaction since that already happened.
        return;
    }

    _beginMultiDocumentTransaction(
        opCtx, txnNumberAndRetryCounter, transactionRuntimeContext, isServerInitiatedTransaction);

    // Remember whether or not this operation is starting a transaction, in case something later
    // in the execution needs to adjust its behavior based on this.
    opCtx->setIsStartingMultiDocumentTransaction(true);
}

void TransactionParticipant::Participant::beginOrContinueTransactionUnconditionally(
    OperationContext* opCtx,
    TxnNumberAndRetryCounter txnNumberAndRetryCounter,
    const boost::optional<TransactionRuntimeContext>& transactionRuntimeContext) {
    invariant(opCtx->inMultiDocumentTransaction());
    opCtx->setActiveTransactionParticipant();

    // We don't check or fetch any on-disk state, so treat the transaction as 'valid' for the
    // purposes of this method and continue the transaction unconditionally
    {
        std::lock_guard<Client> lg(*opCtx->getClient());
        o(lg).isValid = true;
    }

    if (o().activeTxnNumberAndRetryCounter.getTxnNumber() !=
        txnNumberAndRetryCounter.getTxnNumber()) {
        if (!txnNumberAndRetryCounter.getTxnRetryCounter()) {
            txnNumberAndRetryCounter.setTxnRetryCounter(0);
        }
        _beginMultiDocumentTransaction(opCtx, txnNumberAndRetryCounter, transactionRuntimeContext);
    } else {
        invariant(o().txnState.isInSet(TransactionState::kInProgress | TransactionState::kPrepared),
                  str::stream() << "Current state: " << o().txnState);
    }

    // Assume we need to write an abort if we abort this transaction.  This method is called only
    // on secondaries (in which case we never write anything) and when a new primary knows about
    // an in-progress transaction.  If a new primary knows about an in-progress transaction, it
    // needs an abort oplog entry to be written if aborted (because the new primary could not
    // have found out if there wasn't an oplog entry for the new primary).
    p().needToWriteAbortEntry = true;
}

SharedSemiFuture<void> TransactionParticipant::Participant::onExitPrepare() const {
    if (!o().txnState._exitPreparePromise) {
        // The participant is not in prepare, so just return a ready future.
        return Future<void>::makeReady();
    }

    // The participant is in prepare, so return a future that will be signaled when the participant
    // transitions out of prepare.
    return o().txnState._exitPreparePromise->getFuture();
}

SharedSemiFuture<void> TransactionParticipant::Participant::onCompletion() const {
    if (!o().txnState._completionPromise) {
        // The participant is not in progress or in prepare.
        invariant(!o().txnState.isOpen());
        return Future<void>::makeReady();
    }

    // The participant is in progress or in prepare, so return a future that will be signaled when
    // the participant commits or aborts.
    invariant(o().txnState.isOpen());
    return o().txnState._completionPromise->getFuture();
}

SharedSemiFuture<void>
TransactionParticipant::Participant::onConflictingInternalTransactionCompletion(
    OperationContext* opCtx) const {
    auto& retryableWriteTxnParticipantCatalog =
        getRetryableWriteTransactionParticipantCatalog(opCtx);
    invariant(retryableWriteTxnParticipantCatalog.isValid());

    for (const auto& [_, txnParticipant] : retryableWriteTxnParticipantCatalog.getParticipants()) {
        if (txnParticipant._sessionId() == _sessionId() ||
            !txnParticipant._isInternalSessionForRetryableWrite()) {
            continue;
        }
        if (txnParticipant.transactionIsOpen()) {
            return txnParticipant.onCompletion();
        }
    }

    // There is no conflicting internal transaction.
    return Future<void>::makeReady();
}

void TransactionParticipant::Participant::_setReadSnapshot(
    OperationContext* opCtx,
    repl::ReadConcernArgs readConcernArgs,
    const RecoveryUnit::OpenSnapshotOptions& openSnapshotOptions) {
    if (readConcernArgs.getArgsAtClusterTime()) {
        // Read concern code should have already set the timestamp on the recovery unit.
        const auto readTimestamp = readConcernArgs.getArgsAtClusterTime()->asTimestamp();
        const auto ruTs = shard_role_details::getRecoveryUnit(opCtx)->getPointInTimeReadTimestamp();
        invariant(readTimestamp == ruTs,
                  fmt::format("readTimestamp: {}, pointInTime: {}",
                              readTimestamp.toString(),
                              ruTs ? ruTs->toString() : "none"));

        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).transactionMetricsObserver.onChooseReadTimestamp(readTimestamp);
    } else if (readConcernArgs.getLevel() == repl::ReadConcernLevel::kSnapshotReadConcern) {
        // For transactions with read concern level specified as 'snapshot', we will use
        // 'kAllDurableSnapshot' which ensures a snapshot with no 'holes'; that is, it is a state
        // of the system that could be reconstructed from the oplog.
        shard_role_details::getRecoveryUnit(opCtx)->setTimestampReadSource(
            RecoveryUnit::ReadSource::kAllDurableSnapshot);

        const auto readTimestamp =
            repl::StorageInterface::get(opCtx)->getPointInTimeReadTimestamp(opCtx);
        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).transactionMetricsObserver.onChooseReadTimestamp(readTimestamp);
    } else {
        // For transactions with read concern level specified as 'local' or 'majority', we will use
        // 'kNoTimestamp' which gives us the most recent snapshot.  This snapshot may reflect oplog
        // 'holes' from writes earlier than the last applied write which have not yet completed.
        // Using 'kNoTimestamp' ensures that transactions with mode 'local' are always able to read
        // writes from earlier transactions with mode 'local' on the same connection.
        shard_role_details::getRecoveryUnit(opCtx)->setTimestampReadSource(
            RecoveryUnit::ReadSource::kNoTimestamp);
    }

    allocateSnapshotWithConsistentCatalog(opCtx, openSnapshotOptions);
}

TransactionParticipant::OplogSlotReserver::OplogSlotReserver(OperationContext* opCtx,
                                                             int numSlotsToReserve)
    : _opCtx(opCtx), _globalLock(opCtx, MODE_IX) {
    // Stash the transaction on the OperationContext on the stack. At the end of this function it
    // will be unstashed onto the OperationContext.
    TransactionParticipant::SideTransactionBlock sideTxn(opCtx);

    // Begin a new WUOW and reserve a slot in the oplog.
    WriteUnitOfWork wuow(opCtx);
    auto oplogInfo = LocalOplogInfo::get(opCtx);
    _oplogSlots = oplogInfo->getNextOpTimes(opCtx, numSlotsToReserve);

    // Release the WUOW state since this WUOW is no longer in use.
    wuow.release();

    // We must lock the Client to change the Locker on the OperationContext.
    ClientLock lk(opCtx->getClient());
    // Save the RecoveryUnit from the new transaction and replace it with an empty one.
    _recoveryUnit = shard_role_details::releaseAndReplaceRecoveryUnit(opCtx, lk);
    // The recovery unit is detached from the OperationContext, but keep the OperationContext in the
    // case we need to run rollback handlers.
    if (_recoveryUnit) {
        _recoveryUnit->setOperationContext(opCtx);
    }

    // End two-phase locking on locker manually since the WUOW has been released.
    shard_role_details::getLocker(_opCtx)->endWriteUnitOfWork();
}

TransactionParticipant::OplogSlotReserver::~OplogSlotReserver() {
    if (MONGO_unlikely(hangBeforeReleasingTransactionOplogHole.shouldFail())) {
        LOGV2(22520,
              "transaction - hangBeforeReleasingTransactionOplogHole fail point enabled. Blocking "
              "until fail point is disabled");
        hangBeforeReleasingTransactionOplogHole.pauseWhileSet();
    }

    // If the constructor did not complete, we do not attempt to abort the units of work.
    if (_recoveryUnit) {
        // We should be at WUOW nesting level 1, only the top level WUOW for the oplog reservation
        // side transaction.
        _recoveryUnit->abortUnitOfWork();
    }
}

TransactionParticipant::TxnResources::TxnResources(ClientLock& clientLock,
                                                   OperationContext* opCtx,
                                                   StashStyle stashStyle) noexcept {
    // We must hold the Client lock to change the Locker on the OperationContext. Hence the
    // WithLock.

    _ruState = shard_role_details::getWriteUnitOfWork(opCtx)->release();
    shard_role_details::setWriteUnitOfWork(opCtx, nullptr);

    CurOp::get(opCtx)->updateStatsOnTransactionStash(clientLock);
    _locker = shard_role_details::swapLocker(
        opCtx, std::make_unique<Locker>(opCtx->getServiceContext()), clientLock);
    _locker->releaseTicket();
    _locker->unsetThreadId();
    if (opCtx->getLogicalSessionId()) {
        auto& lsid = opCtx->getLogicalSessionId();
        std::string debugInfo = str::stream()
            << "lsid: "sv << lsid->getId() << ", " << lsid->getUid().toString() << ", "
            << lsid->getTxnNumber() << ", " << lsid->getTxnUUID();
        _locker->setDebugInfo(std::move(debugInfo));
    }

    // On secondaries, we yield the locks for transactions.
    if (stashStyle == StashStyle::kSecondary) {
        _lockSnapshot = std::make_unique<Locker::LockSnapshot>();
        // Transactions have at least a global IX lock.
        _locker->releaseWriteUnitOfWorkAndUnlock(_lockSnapshot.get());
    }

    // This thread must still respect the transaction lock timeout, since it can prevent the
    // transaction from making progress.
    auto maxTransactionLockMillis = gMaxTransactionLockRequestTimeoutMillis.load();
    if (stashStyle == StashStyle::kPrimary && maxTransactionLockMillis >= 0) {
        shard_role_details::getLocker(opCtx)->setMaxLockTimeout(
            Milliseconds(maxTransactionLockMillis));
    }

    // On secondaries, max lock timeout must not be set.
    invariant(!(stashStyle == StashStyle::kSecondary &&
                shard_role_details::getLocker(opCtx)->hasMaxLockTimeout()),
              str::stream() << "hasMaxLockTimeout: "
                            << shard_role_details::getLocker(opCtx)->hasMaxLockTimeout());

    _recoveryUnit = shard_role_details::releaseAndReplaceRecoveryUnit(opCtx, clientLock);
    // The recovery unit is detached from the OperationContext, but keep the OperationContext in the
    // case we need to run rollback handlers.
    if (_recoveryUnit) {
        _recoveryUnit->setOperationContext(opCtx);
    }

    _apiParameters = APIParameters::get(opCtx);
    _readConcernArgs = repl::ReadConcernArgs::get(opCtx);
}

TransactionParticipant::TxnResources::~TxnResources() {
    if (!_released && _recoveryUnit) {
        // This should only be reached when aborting a transaction that isn't active, i.e.
        // when starting a new transaction before completing an old one.  So we should
        // be at WUOW nesting level 1 (only the top level WriteUnitOfWork).
        _recoveryUnit->abortUnitOfWork();
        // If locks are not yielded, release them.
        if (!_lockSnapshot) {
            _locker->endWriteUnitOfWork();
        }
        invariant(!_locker->inAWriteUnitOfWork());
    }
}

void TransactionParticipant::TxnResources::release(OperationContext* opCtx) {
    // Perform operations that can fail the release before marking the TxnResources as released.
    ScopeGuard onError([&] {
        // Release any locks acquired as part of lock restoration.
        if (_lockSnapshot) {
            // WUOW should be released before unlocking.
            Locker::WUOWLockSnapshot dummyWUOWLockInfo;
            _locker->releaseWriteUnitOfWork(&dummyWUOWLockInfo);

            Locker::LockSnapshot dummyLockInfo;
            _locker->saveLockStateAndUnlock(&dummyLockInfo);
        }
        // Release the ticket if acquired.
        // restoreWriteUnitOfWorkAndLock() can reacquire the ticket as well.
        if (_locker->getClientState() != Locker::ClientState::kInactive) {
            _locker->releaseTicket();
        }
    });

    // Restore locks if they are yielded.
    if (_lockSnapshot) {
        invariant(!_locker->isLocked());
        // opCtx is passed in to enable the restoration to be interrupted.
        _locker->restoreWriteUnitOfWorkAndLock(opCtx, *_lockSnapshot);
    }
    _locker->reacquireTicket(opCtx);

    if (MONGO_unlikely(restoreLocksFail.shouldFail())) {
        uasserted(ErrorCodes::LockTimeout, str::stream() << "Lock restore failed due to failpoint");
    }

    invariant(!_released);
    _released = true;

    // Successfully reacquired the locks and tickets.
    onError.dismiss();
    _lockSnapshot.reset(nullptr);

    // It is necessary to lock the client to change the Locker on the OperationContext.
    ClientLock lk(opCtx->getClient());
    invariant(shard_role_details::getLocker(opCtx)->getClientState() ==
              Locker::ClientState::kInactive);
    // We intentionally do not capture the return value of shard_role_details::swapLocker(), which
    // is just an empty locker. At the end of the operation, if the transaction is not complete, we
    // will stash the operation context's locker and replace it with a new empty locker.
    shard_role_details::swapLocker(opCtx, std::move(_locker), lk);
    shard_role_details::getLocker(opCtx)->updateThreadIdToCurrentThread();

    auto oldState = shard_role_details::setRecoveryUnit(
        opCtx, std::move(_recoveryUnit), WriteUnitOfWork::RecoveryUnitState::kNotInUnitOfWork, lk);
    invariant(oldState == WriteUnitOfWork::RecoveryUnitState::kNotInUnitOfWork,
              str::stream() << "RecoveryUnit state was " << oldState);

    CurOp::get(opCtx)->updateStatsOnTransactionUnstash(lk);

    shard_role_details::setWriteUnitOfWork(
        opCtx, WriteUnitOfWork::createForSnapshotResume(opCtx, _ruState));

    auto& apiParameters = APIParameters::get(opCtx);
    apiParameters = _apiParameters;

    auto& readConcernArgs = repl::ReadConcernArgs::get(opCtx);
    readConcernArgs = _readConcernArgs;
}

void TransactionParticipant::TxnResources::setNoEvictionAfterCommitOrRollback() {
    _recoveryUnit->setNoEvictionAfterCommitOrRollback();
}

TransactionParticipant::SideTransactionBlock::SideTransactionBlock(OperationContext* opCtx)
    : _opCtx(opCtx) {
    // Do nothing if we are already in a SideTransactionBlock. We can tell we are already in a
    // SideTransactionBlock because there is no top level write unit of work.
    if (!shard_role_details::getWriteUnitOfWork(_opCtx)) {
        return;
    }

    // Release WUOW.
    _ruState = shard_role_details::getWriteUnitOfWork(_opCtx)->release();
    shard_role_details::setWriteUnitOfWork(_opCtx, nullptr);

    // Remember the locking state of WUOW, opt out two-phase locking, but don't release locks.
    shard_role_details::getLocker(_opCtx)->releaseWriteUnitOfWork(&_WUOWLockSnapshot);

    // Release recovery unit, saving the recovery unit off to the side, keeping open the storage
    // transaction.
    {
        ClientLock clientLock(_opCtx->getClient());
        _recoveryUnit = shard_role_details::releaseAndReplaceRecoveryUnit(_opCtx, clientLock);
    }
}

TransactionParticipant::SideTransactionBlock::~SideTransactionBlock() {
    if (!_recoveryUnit) {
        return;
    }

    // Restore locker's state about WUOW.
    shard_role_details::getLocker(_opCtx)->restoreWriteUnitOfWork(_WUOWLockSnapshot);

    // Restore recovery unit.
    {
        ClientLock lk(_opCtx->getClient());
        auto oldState = shard_role_details::setRecoveryUnit(
            _opCtx,
            std::move(_recoveryUnit),
            WriteUnitOfWork::RecoveryUnitState::kNotInUnitOfWork,
            lk);
        invariant(oldState == WriteUnitOfWork::RecoveryUnitState::kNotInUnitOfWork,
                  str::stream() << "RecoveryUnit state was " << oldState);
    }

    // Restore WUOW.
    shard_role_details::setWriteUnitOfWork(
        _opCtx, WriteUnitOfWork::createForSnapshotResume(_opCtx, _ruState));
}

void TransactionParticipant::Participant::_stashActiveTransaction(OperationContext* opCtx) {
    if (p().inShutdown) {
        return;
    }

    invariant(o().activeTxnNumberAndRetryCounter.getTxnNumber() == opCtx->getTxnNumber());

    ClientLock lk(opCtx->getClient());
    {
        auto tickSource = opCtx->getServiceContext()->getTickSource();
        o(lk).transactionMetricsObserver.onStash(
            opCtx, ServerTransactionsMetrics::get(opCtx), tickSource);

        auto curop = CurOp::get(opCtx);
        o(lk).transactionMetricsObserver.onTransactionOperation(opCtx,
                                                                curop->debug().getAdditiveMetrics(),
                                                                curop->getPrepareReadConflicts(),
                                                                curop->getOperationStorageMetrics(),
                                                                o().txnState.isPrepared());
    }

    invariant(!o().txnResourceStash);
    // If this is a prepared transaction, invariant that it does not hold the RSTL lock.
    invariant(!o().txnState.isPrepared() || !shard_role_details::getLocker(opCtx)->isRSTLLocked(),
              str::stream() << "transaction is prepared: " << o().txnState.isPrepared()
                            << ", isRSTLLocked: "
                            << shard_role_details::getLocker(opCtx)->isRSTLLocked());
    auto stashStyle = opCtx->writesAreReplicated() ? TxnResources::StashStyle::kPrimary
                                                   : TxnResources::StashStyle::kSecondary;
    o(lk).txnResourceStash = TxnResources(lk, opCtx, stashStyle);
}


void TransactionParticipant::Participant::registerSessionYield(OperationContext* opCtx) {
    auto& registration = getSessionYieldRegistration(opCtx);

    std::shared_ptr<Atomic<int32_t>> activeYields;
    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        if (!o(lk).activeYields) {
            o(lk).activeYields = std::make_shared<Atomic<int32_t>>(0);
        }
        activeYields = o(lk).activeYields;
    }

    if (registration.activeYields == activeYields) {
        return;
    }
    registration.release();
    activeYields->fetchAndAdd(1);
    registration.activeYields = std::move(activeYields);
}

void TransactionParticipant::releaseSessionYield(OperationContext* opCtx) {
    getSessionYieldRegistration(opCtx).release();
}

void TransactionParticipant::Participant::stashTransactionResources(OperationContext* opCtx) {
    if (opCtx->getClient()->isInDirectClient()) {
        return;
    }
    invariant(opCtx->getTxnNumber());

    if (o().txnState.isOpen()) {
        _stashActiveTransaction(opCtx);
    }
}

void TransactionParticipant::Participant::_releaseTransactionResourcesToOpCtx(
    OperationContext* opCtx, MaxLockTimeout maxLockTimeout) {
    // Transaction resources already exist for this transaction.  Transfer them from the
    // stash to the operation context.
    //
    // Because TxnResources::release must acquire the Client lock midway through, and because we
    // must hold the Client clock to mutate txnResourceStash, we jump through some hoops here to
    // move the TxnResources in txnResourceStash into a local variable that can be manipulated
    // without holding the Client lock.
    auto tempTxnResourceStash = [&]() noexcept {
        using std::swap;
        boost::optional<TxnResources> trs;
        std::lock_guard<Client> lk(*opCtx->getClient());
        swap(trs, o(lk).txnResourceStash);
        return trs;
    }();

    ScopeGuard releaseOnError([&] {
        // Restore the lock resources back to transaction participant.
        using std::swap;
        std::lock_guard<Client> lk(*opCtx->getClient());
        swap(o(lk).txnResourceStash, tempTxnResourceStash);
    });

    invariant(tempTxnResourceStash);
    auto stashLocker = tempTxnResourceStash->locker();
    invariant(stashLocker);

    if (maxLockTimeout == MaxLockTimeout::kNotAllowed) {
        stashLocker->unsetMaxLockTimeout();
    } else {
        // If maxTransactionLockRequestTimeoutMillis is set, then we will ensure no
        // future lock request waits longer than maxTransactionLockRequestTimeoutMillis
        // to acquire a lock. This is to avoid deadlocks and minimize non-transaction
        // operation performance degradations.
        auto maxTransactionLockMillis = gMaxTransactionLockRequestTimeoutMillis.load();
        if (maxTransactionLockMillis >= 0) {
            stashLocker->setMaxLockTimeout(Milliseconds(maxTransactionLockMillis));
        }
    }

    tempTxnResourceStash->release(opCtx);
    releaseOnError.dismiss();
}

void TransactionParticipant::Participant::unstashTransactionResources(
    OperationContext* opCtx,
    const std::string& cmdName,
    bool forUnyield,
    const RecoveryUnit::OpenSnapshotOptions& openSnapshotOptions) {
    invariant(!opCtx->getClient()->isInDirectClient());
    invariant(opCtx->getTxnNumber());

    // Verify that transaction number and mode are as expected.
    if (opCtx->inMultiDocumentTransaction()) {
        uassert(ErrorCodes::NoSuchTransaction,
                str::stream() << "Attempted to run '" << cmdName << "' inside a transaction with "
                              << "session id" << _sessionId() << " and transaction number "
                              << *opCtx->getTxnNumber()
                              << " but the active transaction number on the session is "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber(),
                *opCtx->getTxnNumber() == o().activeTxnNumberAndRetryCounter.getTxnNumber());

        uassert(6611000,
                str::stream() << "Attempted to use the active transaction number "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber() << " in session "
                              << _sessionId()
                              << " to run a transaction but it corresponds to a retryable write",
                !o().txnState.isInRetryableWriteMode());
    } else {
        uassert(6564100,
                str::stream() << "Attempted to run '" << cmdName << "' as a retryable write with "
                              << "session id" << _sessionId() << " and transaction number "
                              << *opCtx->getTxnNumber()
                              << " but the active transaction number on the session is "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber(),
                *opCtx->getTxnNumber() == o().activeTxnNumberAndRetryCounter.getTxnNumber());
        uassert(6611001,
                str::stream() << "Attempted to use the active transaction number "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber() << " in session "
                              << _sessionId()
                              << " to run a retryable write but it corresponds to a transaction",
                o().txnState.isInRetryableWriteMode());
    }

    if (cmdName == "abortTransaction" &&
        (o().txnState.isAbortedWithoutPrepare() || o().txnState.isInProgress() ||
         o().txnState.isCommitted())) {
        // Explicitly set lastOp so that the abort for an internal transaction waits for write
        // concern in the service entry point. This is used by internal transactions (via the
        // cleanup abort) to ensure that the speculative snapshot the transaction was operating on
        // has been replicated to secondaries.
        //
        // Note that setLastOpToSystemLastOpTime() requires us to not be in a write unit of work,
        // and so it must be set before we set the write unit of work later in this function.
        //
        // We also want to wait to make sure a commit transaction entry has been replicated to
        // secondaries before officially telling the client that the transaction has already been
        // committed when we try to abort.
        repl::ReplClientInfo::forClient(opCtx->getClient()).setLastOpToSystemLastOpTime(opCtx);
    }

    // If this is not a multi-document transaction, there is nothing to unstash.
    if (o().txnState.isInRetryableWriteMode()) {
        invariant(!o().txnResourceStash);
        return;
    }

    _checkIsCommandValidWithTxnState({*opCtx->getTxnNumber()}, cmdName);
    if (o().txnResourceStash) {
        MaxLockTimeout maxLockTimeout;

        if (opCtx->writesAreReplicated()) {
            // Primaries should respect the transaction lock timeout, since it can prevent
            // the transaction from making progress.
            maxLockTimeout = MaxLockTimeout::kAllowed;
        } else {
            // Max lock timeout must not be set on secondaries, since secondary oplog application
            // cannot fail.
            maxLockTimeout = MaxLockTimeout::kNotAllowed;
        }

        // When we release transaction resources to the opCtx, the default behavior is to reacquire
        // admission tickets. This scoped priority allows us to conditionally skip acquisition for
        // specific commands.
        boost::optional<ScopedAdmissionPriority<ExecutionAdmissionContext>> admissionPriority;
        if (o().txnState.isPrepared() || cmdName == "prepareTransaction" ||
            cmdName == "commitTransaction" || cmdName == "abortTransaction") {
            // commitTransaction and abortTransaction commands can skip ticketing mechanism as they
            // don't acquire any new storage resources (except writing to oplog) but they release
            // any claimed storage resources.
            // Prepared transactions or attempts to prepare a transaction should not acquire ticket.
            // Else, it can deadlock with other non-transactional operations that have exhausted the
            // write tickets and are blocked on them due to prepare or lock conflict. See
            // SERVER-41980 and SERVER-92292.
            admissionPriority.emplace(opCtx, AdmissionContext::Priority::kExempt);
        }

        _releaseTransactionResourcesToOpCtx(opCtx, maxLockTimeout);

        std::lock_guard<Client> lg(*opCtx->getClient());
        o(lg).transactionMetricsObserver.onUnstash(opCtx,
                                                   ServerTransactionsMetrics::get(opCtx),
                                                   opCtx->getServiceContext()->getTickSource());
        return;
    }

    uassert(9183900,
            str::stream()
                << "Expected to have a transaction resource stash when unyielding, but did not.",
            !forUnyield);

    // If we have no transaction resources then we cannot be prepared. If we're not in progress,
    // we don't do anything else.
    invariant(!o().txnState.isPrepared());

    if (!o().txnState.isInProgress()) {
        // At this point we're either committed and this is a 'commitTransaction' command, or we
        // are in the process of committing.
        return;
    }

    // All locks of transactions must be acquired inside the global WUOW so that we can
    // yield and restore all locks on state transition. Otherwise, we'd have to remember
    // which locks are managed by WUOW.
    invariant(!shard_role_details::getLocker(opCtx)->isLocked());
    invariant(!shard_role_details::getLocker(opCtx)->isRSTLLocked() ||
              gFeatureFlagIntentRegistration.isEnabled());
    invariant(!shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());

    // If maxTransactionLockRequestTimeoutMillis is set, then we will ensure no
    // future lock request waits longer than maxTransactionLockRequestTimeoutMillis
    // to acquire a lock. This is to avoid deadlocks and minimize non-transaction
    // operation performance degradations.
    auto maxTransactionLockMillis = gMaxTransactionLockRequestTimeoutMillis.load();
    if (opCtx->writesAreReplicated() && maxTransactionLockMillis >= 0) {
        shard_role_details::getLocker(opCtx)->setMaxLockTimeout(
            Milliseconds(maxTransactionLockMillis));
    }

    // On secondaries, max lock timeout must not be set.
    invariant(opCtx->writesAreReplicated() ||
                  !shard_role_details::getLocker(opCtx)->hasMaxLockTimeout(),
              str::stream() << "writes are replicated: " << opCtx->writesAreReplicated()
                            << ", hasMaxLockTimeout: "
                            << shard_role_details::getLocker(opCtx)->hasMaxLockTimeout());

    // Storage engine transactions may be started in a lazy manner. By explicitly
    // starting here we ensure that a point-in-time snapshot is established during the
    // first operation of a transaction.
    //
    // Active transactions are protected by the locking subsystem, so we must always hold at least a
    // Global intent lock before starting a transaction.  We pessimistically acquire an intent
    // exclusive lock here because we might be doing writes in this transaction, and it is currently
    // not deadlock-safe to upgrade IS to IX.
    Lock::GlobalLock globalLock(
        opCtx,
        MODE_IX,
        Lock::GlobalLockOptions{.explicitIntent =
                                    rss::consensus::IntentRegistry::Intent::LocalWrite});

    // This begins the storage transaction and so we do it after acquiring the global lock.
    _setReadSnapshot(opCtx, repl::ReadConcernArgs::get(opCtx), openSnapshotOptions);

    // Stashed transaction resources do not exist for this in-progress multi-document transaction.
    // Set up the transaction resources on the opCtx. Must be done after setting up the read
    // snapshot.
    shard_role_details::setWriteUnitOfWork(opCtx, std::make_unique<WriteUnitOfWork>(opCtx));

    // The Client lock must not be held when executing this failpoint as it will block currentOp
    // execution.
    if (MONGO_unlikely(hangAfterPreallocateSnapshot.shouldFail())) {
        CurOpFailpointHelpers::waitWhileFailPointEnabled(
            &hangAfterPreallocateSnapshot, opCtx, "hangAfterPreallocateSnapshot");
    }

    {
        std::lock_guard<Client> lg(*opCtx->getClient());
        o(lg).transactionMetricsObserver.onUnstash(opCtx,
                                                   ServerTransactionsMetrics::get(opCtx),
                                                   opCtx->getServiceContext()->getTickSource());
    }
}

void TransactionParticipant::Participant::refreshLocksForPreparedTransaction(
    OperationContext* opCtx, bool yieldLocks) {
    // The opCtx will be used to swap locks, so it cannot hold any lock.
    invariant(!shard_role_details::getLocker(opCtx)->isRSTLLocked());
    invariant(!shard_role_details::getLocker(opCtx)->isLocked());

    // The node must have txn resource.
    invariant(o().txnResourceStash);
    invariant(o().txnState.isPrepared());

    ScopedAdmissionPriority<ExecutionAdmissionContext> skipTicketAcquisition(
        opCtx, AdmissionContext::Priority::kExempt);
    _releaseTransactionResourcesToOpCtx(opCtx, MaxLockTimeout::kNotAllowed);

    // Transfer the txn resource back from the operation context to the stash.
    auto stashStyle =
        yieldLocks ? TxnResources::StashStyle::kSecondary : TxnResources::StashStyle::kPrimary;
    ClientLock lk(opCtx->getClient());
    o(lk).txnResourceStash = TxnResources(lk, opCtx, stashStyle);
}

std::pair<Timestamp, absl::flat_hash_set<NamespaceString>>
TransactionParticipant::Participant::prepareTransaction(
    OperationContext* opCtx, boost::optional<repl::OpTime> prepareOptime) {

    boost::optional<rss::consensus::IntentGuard> txnGuard;
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        txnGuard.emplace(rss::consensus::IntentRegistry::Intent::BlockingWrite, opCtx);
    }

    ScopeGuard abortGuard([&] {
        // Prepare transaction on secondaries should always succeed.
        invariant(!prepareOptime);

        try {
            // This shouldn't cause deadlocks with other prepared txns, because the acquisition
            // of RSTL lock inside abortTransaction will be no-op since we already have it.
            // This abortGuard gets dismissed before we release the RSTL while transitioning to
            // the prepared state.
            UninterruptibleLockGuard noInterrupt(opCtx);  // NOLINT.
            abortTransaction(opCtx);
        } catch (...) {
            // It is illegal for aborting a prepared transaction to fail for any reason, so we crash
            // instead.
            LOGV2_FATAL_CONTINUE(22525,
                                 "Caught exception during abort of prepared transaction",
                                 "txnNumber"_attr = opCtx->getTxnNumber(),
                                 "lsid"_attr = _sessionId().toBSON(),
                                 "error"_attr = exceptionToStatus());
            std::terminate();
        }
    });

    auto* completedTransactionOperations = retrieveCompletedTransactionOperations(opCtx);

    // Ensure that no transaction operations were done against temporary collections.
    // Transactions should not operate on temporary collections because they are for internal use
    // only and are deleted on both repl stepup and server startup.

    // Create a set of collection UUIDs through which to iterate, so that we do not recheck the same
    // collection multiple times: it is a costly check.
    auto transactionOperationUuids = completedTransactionOperations->getCollectionUUIDs();
    auto catalog = CollectionCatalog::get(opCtx);

    for (const auto& uuid : transactionOperationUuids) {
        auto collection = catalog->lookupCollectionByUUID(opCtx, uuid);
        uassert(ErrorCodes::OperationNotSupportedInTransaction,
                str::stream() << "prepareTransaction failed because one of the transaction "
                                 "operations was done against a temporary collection '"
                              << collection->ns().toStringForErrorMsg() << "'.",
                !collection->isTemporary());
    }

    boost::optional<OplogSlotReserver> oplogSlotReserver;
    OplogSlot prepareOplogSlot;
    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        // This check is necessary in order to avoid a race where a session with an active (but not
        // prepared) transaction is killed, but it still ends up in the prepared state
        opCtx->checkForInterrupt();
        o(lk).txnState.transitionTo(TransactionState::kPrepared);
    }

    auto applyOpsOplogSlotAndOperationAssignment = completedTransactionOperations->getApplyOpsInfo(
        getMaxNumberOfTransactionOperationsInSingleOplogEntry(),
        getMaxSizeOfTransactionOperationsInSingleOplogEntryBytes(),
        /*prepare=*/true);
    std::vector<OplogSlot> reservedSlots;
    if (prepareOptime) {
        // On secondary, we just prepare the transaction and discard the buffered ops.
        prepareOplogSlot = OplogSlot(*prepareOptime);
        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).prepareOpTime = *prepareOptime;
        reservedSlots.push_back(prepareOplogSlot);
    } else {
        // Even if the prepared transaction contained no statements, we always reserve at least
        // 1 oplog slot for the prepare oplog entry.  The result of getApplyOpsInfo should
        // reflect that.
        auto numSlotsToReserve = applyOpsOplogSlotAndOperationAssignment.numberOfOplogSlotsRequired;
        dassert(numSlotsToReserve >= 1);
        oplogSlotReserver.emplace(opCtx, static_cast<int>(numSlotsToReserve));
        invariant(oplogSlotReserver->getSlots().size() >= 1);
        prepareOplogSlot = oplogSlotReserver->getLastSlot();
        reservedSlots = oplogSlotReserver->getSlots();
        invariant(o().prepareOpTime.isNull(),
                  str::stream() << "This transaction has already reserved a prepareOpTime at: "
                                << o().prepareOpTime.toString());

        {
            std::lock_guard<Client> lk(*opCtx->getClient());
            o(lk).prepareOpTime = prepareOplogSlot;
        }

        if (MONGO_unlikely(hangAfterReservingPrepareTimestamp.shouldFail())) {
            // This log output is used in js tests so please leave it.
            LOGV2(22521,
                  "transaction - hangAfterReservingPrepareTimestamp fail point "
                  "enabled. Blocking until fail point is disabled. Prepare OpTime: "
                  "{prepareOpTime}",
                  "prepareOpTime"_attr = prepareOplogSlot);
            hangAfterReservingPrepareTimestamp.pauseWhileSet();
        }
    }

    auto opObserver = opCtx->getServiceContext()->getOpObserver();
    const auto wallClockTime = opCtx->fastClockSource().now();
    opObserver->preTransactionPrepare(opCtx,
                                      reservedSlots,
                                      *completedTransactionOperations,
                                      applyOpsOplogSlotAndOperationAssignment,
                                      wallClockTime);

    shard_role_details::getRecoveryUnit(opCtx)->setPrepareTimestamp(
        prepareOplogSlot.getTimestamp());
    if (gFeatureFlagPreparedTransactionsPreciseCheckpoints.isEnabled()) {
        shard_role_details::getRecoveryUnit(opCtx)->setPreparedId(
            prepareOplogSlot.getTimestamp().asULL());
    }
    shard_role_details::getWriteUnitOfWork(opCtx)->prepare();
    p().needToWriteAbortEntry = true;

    // Don't write oplog entry on secondaries.
    if (opCtx->writesAreReplicated()) {
        // We write the oplog entry in a side transaction so that we do not commit the now-prepared
        // transaction. See SERVER-34824.
        TransactionParticipant::SideTransactionBlock sideTxn(opCtx);

        writeConflictRetry(opCtx, "onTransactionPrepare", NamespaceString::kRsOplogNamespace, [&] {
            WriteUnitOfWork wuow(opCtx);
            opObserver->onTransactionPrepare(
                opCtx,
                reservedSlots,
                *completedTransactionOperations,
                applyOpsOplogSlotAndOperationAssignment,
                p().transactionOperations.getExpectAvailable().getNumberOfPrePostImagesToWrite(),
                wallClockTime);
            wuow.commit();
        });
    }

    opObserver->postTransactionPrepare(opCtx, reservedSlots, *completedTransactionOperations);

    abortGuard.dismiss();

    {
        const auto ticks = opCtx->getServiceContext()->getTickSource()->getTicks();
        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).transactionMetricsObserver.onPrepare(ServerTransactionsMetrics::get(opCtx), ticks);

        // Ensure the lastWriteOpTime is set. This is needed so that we can correctly assign the
        // prevOpTime for commit and abort oplog entries if a failover happens after the prepare.
        // This value is updated in _registerCacheUpdateOnCommit, but only on primaries. We
        // update the lastWriteOpTime here so that it is also available to secondaries. We can
        // count on it to persist since we never invalidate prepared transactions.
        o(lk).lastWriteOpTime = prepareOplogSlot;
    }

    if (MONGO_unlikely(hangAfterSettingPrepareStartTime.shouldFail())) {
        LOGV2(22522,
              "transaction - hangAfterSettingPrepareStartTime fail point enabled. Blocking "
              "until fail point is disabled");
        hangAfterSettingPrepareStartTime.pauseWhileSet();
    }

    // We unlock the RSTL to allow prepared transactions to survive state transitions. This should
    // be the last thing we do since a state transition may happen immediately after releasing the
    // RSTL.
    const bool unlocked = shard_role_details::getLocker(opCtx)->unlockRSTLforPrepare();
    invariant(unlocked || gFeatureFlagIntentRegistration.isEnabled());
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        rss::consensus::IntentRegistry::get(opCtx).deregisterTokensForSession(opCtx, _sessionId());
    }

    return {prepareOplogSlot.getTimestamp(), o().affectedNamespaces};
}

void TransactionParticipant::Participant::restorePreparedTxnFromPreciseCheckpoint(
    OperationContext* opCtx, SessionTxnRecordForPrepareRecovery txnRecord) {
    // This should only be called during replication recovery after both checking out the prepared
    // transaction's session, reclaiming its storage engine transaction, and retaking the
    // appropriate locks.
    invariant(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
    invariant(opCtx->getTxnNumber() == txnRecord.getTxnNum());
    invariant(!o().txnResourceStash);

    // These should always have their default value.
    invariant(p().overwrittenStatus);
    invariant(!p().inShutdown);

    // These should have been set earlier during beginOrContinueTransactionUnconditionally().
    invariant(p().needToWriteAbortEntry);
    invariant(p().autoCommit == boost::optional<bool>(false));

    {
        std::lock_guard<Client> lg(*opCtx->getClient());
        o(lg).txnState.transitionTo(TransactionState::kPrepared);
        o(lg).activeTxnNumberAndRetryCounter.setTxnNumber(txnRecord.getTxnNum());
        o(lg).activeTxnNumberAndRetryCounter.setTxnRetryCounter([&] {
            if (txnRecord.getTxnRetryCounter().has_value()) {
                return *txnRecord.getTxnRetryCounter();
            }
            return 0;
        }());
        o(lg).lastWriteOpTime = txnRecord.getLastWriteOpTime();

        o(lg).prepareOpTime = txnRecord.getLastWriteOpTime();
        auto* recoveryUnit = shard_role_details::getRecoveryUnit(opCtx);
        recoveryUnit->setPrepareTimestamp(o(lg).prepareOpTime.getTimestamp());
        // Reclaim bypasses prepareUnitOfWork, which sets this flag after WT prepare.
        recoveryUnit->setNoEvictionAfterCommitOrRollback();

        for (auto&& ns : txnRecord.getAffectedNamespaces()) {
            o(lg).affectedNamespaces.emplace(std::move(ns));
        }
        p().preparedSizeMetadata = std::move(txnRecord.getSizeMetadata());

        p().recoveredFromPreciseCheckpointRequiresOplogScan = true;
        p().transactionOperations.markAsUnavailable();
        p().activeTxnCommittedStatements.markAsUnavailable();

        o(lg)
            .transactionMetricsObserver.getSingleTransactionStats()
            .setRecoveredFromPreciseCheckpoint(true);

        // This should be called after checking out the session without refresh, which already sets
        // isValid.
        invariant(o().isValid);
    }

    const bool unlocked = shard_role_details::getLocker(opCtx)->unlockRSTLforPrepare();
    invariant(unlocked || gFeatureFlagIntentRegistration.isEnabled());
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        rss::consensus::IntentRegistry::get(opCtx).deregisterTokensForSession(opCtx, _sessionId());
    }

    // Re-seed the in-memory fast count changes for the restored prepared transaction.
    if (isReplicatedFastCountEnabled(opCtx)) {
        if (const auto& sizeMetadata = p().preparedSizeMetadata) {
            const auto catalog = CollectionCatalog::get(opCtx);
            for (const auto& metadata : *sizeMetadata) {
                const Collection* collection =
                    catalog->lookupCollectionByUUID(opCtx, metadata.getUuid());
                massert(12615200,
                        fmt::format("Expected catalog to contain namespace string for collection "
                                    "in config.transactions with UUID {}",
                                    metadata.getUuid().toString()),
                        collection);
                UncommittedFastCountChanges::record(
                    opCtx,
                    collection->ns(),
                    metadata.getUuid(),
                    UncommittedFastCountChange{
                        .delta = {.size = metadata.getSz(), .count = metadata.getCt()},
                        .recordStore = collection->getRecordStore(),
                    });
            }
        }
    }
}

void TransactionParticipant::Participant::setPrepareOpTimeForRecovery(OperationContext* opCtx,
                                                                      repl::OpTime prepareOpTime) {
    std::lock_guard<Client> lk(*opCtx->getClient());
    o(lk).recoveryPrepareOpTime = prepareOpTime;
}

repl::OpTime TransactionParticipant::Participant::getPrepareOpTimeForRecovery() const {
    return o().recoveryPrepareOpTime;
}

void TransactionParticipant::Participant::addTransactionOperation(
    OperationContext* opCtx, const repl::ReplOperation& operation) {
    // Ensure that we only ever add operations to an in progress transaction.
    if (!o().txnState.isInProgress() && _isInternalSessionForRetryableWrite()) {
        // Throw a uassert error instead of an invariant error if this is a retryable internal
        // transaction since all write statements are allowed to bypass the checks in
        // beginOrContinue if the transaction has already committed.
        uasserted(5875606,
                  "Cannot perform writes in a retryable internal transaction that has already "
                  "committed, aborted or prepared");
    }
    invariant(o().txnState.isInProgress(), str::stream() << "Current state: " << o().txnState);

    invariant(p().autoCommit);
    invariant(!*p().autoCommit);
    invariant(o().activeTxnNumberAndRetryCounter.getTxnNumber() != kUninitializedTxnNumber);
    invariant(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());

    auto transactionSizeLimitBytes = static_cast<std::size_t>(gTransactionSizeLimitBytes.load());
    uassertStatusOK(p().transactionOperations.getExpectAvailable().addOperation(
        operation, transactionSizeLimitBytes));

    addToAffectedNamespaces(opCtx, operation.getNss());
}

TransactionOperations* TransactionParticipant::Participant::retrieveCompletedTransactionOperations(
    OperationContext* opCtx) {

    // Ensure that we only ever retrieve a transaction's completed operations when in progress
    // or prepared.
    invariant(o().txnState.isInSet(TransactionState::kInProgress | TransactionState::kPrepared),
              str::stream() << "Current state: " << o().txnState);

    tassert(11373101,
            "Prepared transactions recovered from a precise checkpoint should not have "
            "transactionOperations",
            !p().recoveredFromPreciseCheckpointRequiresOplogScan);

    return &(p().transactionOperations.getExpectAvailable());
}

BSONObj TransactionParticipant::Participant::getResponseMetadata(OperationContext* opCtx) {
    BSONObjBuilder bob;
    bob.append(TxnResponseMetadata::kReadOnlyFieldName,
               // An in progress transaction cannot have gone through prepare recovery, so
               // transactionOperations should always be available.
               o().txnState.isInSet(TransactionState::kInProgress) &&
                   p().transactionOperations.getExpectAvailable().isEmpty());
    // Attach the participant's current replication term so the originating router can detect a
    // participant that changed primaries mid-transaction.
    // TODO SERVER-130332: Replace '$replData.term' with a dedicated 'participantTerm' field.
    if (opCtx->inMultiDocumentTransaction()) {
        if (auto* replCoord = repl::ReplicationCoordinator::get(opCtx)) {
            rpc::ReplSetMetadata::appendTermOnly(&bob, replCoord->getTerm());
        }
    }
    return bob.obj();
}

void TransactionParticipant::Participant::clearOperationsInMemory(OperationContext* opCtx) {
    // Ensure that we only ever end a prepared or in-progress transaction.
    invariant(o().txnState.isInSet(TransactionState::kPrepared | TransactionState::kInProgress),
              str::stream() << "Current state: " << o().txnState);
    invariant(p().autoCommit);
    // Note this will blindly reset an "unavailable" transactionOperations after a prepare recovery,
    // but this is fine since the end state is the same whether the operations were available or not
    // before being cleared.
    p().transactionOperations.reset();
    // The commit observer has already echoed the commit-time accounting metadata into the commit
    // oplog entry, so drop it here rather than retaining it until the session is reset or removed.
    p().endOfTransactionScopes = boost::none;
}

void TransactionParticipant::Participant::commitUnpreparedTransaction(OperationContext* opCtx) {
    uassert(ErrorCodes::InvalidOptions,
            "commitTransaction must provide commitTimestamp to prepared transaction.",
            !o().txnState.isPrepared());

    boost::optional<rss::consensus::IntentGuard> txnGuard;
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        txnGuard.emplace(rss::consensus::IntentRegistry::Intent::Write, opCtx);
    }

    auto* txnOps = retrieveCompletedTransactionOperations(opCtx);
    auto opObserver = opCtx->getServiceContext()->getOpObserver();
    invariant(opObserver);

    // Serialize transaction statements to BSON and determine their assignment to "applyOps"
    // entries.
    const auto applyOpsOplogSlotAndOperationAssignment =
        txnOps->getApplyOpsInfo(getMaxNumberOfTransactionOperationsInSingleOplogEntry(),
                                getMaxSizeOfTransactionOperationsInSingleOplogEntryBytes(),
                                /*prepare=*/false);

    // Reserve all the optimes for the applyOps operations and any pre/post images.
    std::vector<OplogSlot> reservedSlots;
    if (!txnOps->isEmpty()) {
        reservedSlots = LocalOplogInfo::get(opCtx)->getNextOpTimes(
            opCtx, applyOpsOplogSlotAndOperationAssignment.numberOfOplogSlotsRequired);
    }

    OpStateAccumulator opAccumulator;
    opObserver->onUnpreparedTransactionCommit(
        opCtx, reservedSlots, *txnOps, applyOpsOplogSlotAndOperationAssignment, &opAccumulator);

    // Read-only transactions with all read concerns must wait for any data they read to be majority
    // committed. For local read concern this is to match majority read concern. For both local and
    // majority read concerns we do an untimestamped read, so we have no read timestamp to wait on.
    // Instead, we write a noop which is guaranteed to have a greater OpTime than any writes we
    // read.
    //
    // TODO (SERVER-41165): Snapshot read concern should wait on the read timestamp instead.
    auto wc = opCtx->getWriteConcern();
    auto needsNoopWrite = txnOps->isEmpty() && !opCtx->getWriteConcern().usedDefaultConstructedWC;

    auto operationCount = p().transactionOperations.getExpectAvailable().numOperations();
    auto oplogOperationBytes =
        p().transactionOperations.getExpectAvailable().getTotalOperationBytes();
    clearOperationsInMemory(opCtx);

    // _commitStorageTransaction can throw, but it is safe for the exception to be bubbled up to
    // the caller, since the transaction can still be safely aborted at this point.
    _commitStorageTransaction(opCtx);

    _finishCommitTransaction(opCtx,
                             operationCount,
                             oplogOperationBytes,
                             opAccumulator.opTime.writeOpTime.getTimestamp());

    if (needsNoopWrite) {
        performNoopWrite(
            opCtx, str::stream() << "read-only transaction with writeConcern " << wc.toBSON());
    }
}

void TransactionParticipant::Participant::commitPreparedTransaction(
    OperationContext* opCtx,
    Timestamp commitTimestamp,
    boost::optional<repl::OpTime> commitOplogEntryOpTime) {
    // A correctly functioning coordinator could hit this uassert. This could happen if this
    // participant shard failed over and the new primary majority committed prepare without this
    // node in its majority. The coordinator could legally send commitTransaction with a
    // commitTimestamp to this shard but target the old primary (this node) that has yet to prepare
    // the transaction. We uassert since this node cannot commit the transaction.
    if (!o().txnState.isPrepared()) {
        uasserted(ErrorCodes::InvalidOptions,
                  "commitTransaction cannot provide commitTimestamp to unprepared transaction.");
    }

    // Re-acquire the RSTL to prevent state transitions while committing the transaction. When the
    // transaction was prepared, we dropped the RSTL.
    boost::optional<rss::consensus::IntentGuard> txnGuard;
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        uassert(ErrorCodes::NotWritablePrimary,
                "Not primary so we cannot commit a prepared transaction",
                rss::consensus::IntentRegistry::get(opCtx->getServiceContext())
                        .canDeclareIntent(rss::consensus::IntentRegistry::Intent::Write, opCtx) ||
                    !opCtx->writesAreReplicated());
        txnGuard.emplace(rss::consensus::IntentRegistry::Intent::BlockingWrite, opCtx);
    }
    repl::ReplicationStateTransitionLockGuard rstl(opCtx, MODE_IX);

    // Prepared transactions cannot hold the RSTL, or else they will deadlock with state
    // transitions. If we do not commit the transaction we must unlock the RSTL explicitly so two
    // phase locking doesn't hold onto it.
    ScopeGuard unlockGuard([&] {
        invariant(shard_role_details::getLocker(opCtx)->unlockRSTLforPrepare() ||
                  gFeatureFlagIntentRegistration.isEnabled());
    });

    const auto replCoord = repl::ReplicationCoordinator::get(opCtx);

    if (opCtx->writesAreReplicated()) {
        uassert(ErrorCodes::NotWritablePrimary,
                "Not primary so we cannot commit a prepared transaction",
                replCoord->canAcceptWritesForDatabase(opCtx, DatabaseName::kAdmin));
    }

    uassert(
        ErrorCodes::InvalidOptions, "'commitTimestamp' cannot be null", !commitTimestamp.isNull());

    const auto prepareTimestamp = o().prepareOpTime.getTimestamp();

    uassert(ErrorCodes::InvalidOptions,
            "'commitTimestamp' must be greater than or equal to 'prepareTimestamp'",
            commitTimestamp >= prepareTimestamp);

    if (!commitOplogEntryOpTime) {
        // A correctly functioning coordinator could hit this uassert. This could happen if this
        // participant shard failed over and the new primary majority committed prepare but has yet
        // to communicate that to this node. The coordinator could legally send commitTransaction
        // with a commitTimestamp to this shard but target the old primary (this node) that does not
        // yet know prepare is majority committed. We uassert since the commit oplog entry would be
        // written in an old term and be guaranteed to roll back. This makes it easier to write
        // correct tests, consider fewer participant commit cases, and catch potential bugs since
        // hitting this uassert correctly is unlikely.
        uassert(ErrorCodes::InvalidOptions,
                "commitTransaction for a prepared transaction cannot be run before its prepare "
                "oplog entry has been majority committed",
                replCoord->getLastCommittedOpTime().getTimestamp() >= prepareTimestamp ||
                    MONGO_unlikely(skipCommitTxnCheckPrepareMajorityCommitted.shouldFail()));
    }

    try {
        // We can no longer uassert without terminating.
        unlockGuard.dismiss();

        // Once entering "committing with prepare" we cannot throw an exception,
        // and therefore our lock acquisitions cannot be interruptible.
        UninterruptibleLockGuard noInterrupt(opCtx);  // NOLINT.

        // On secondary, we generate a fake empty oplog slot, since it's not used by opObserver.
        OplogSlot commitOplogSlot;
        boost::optional<OplogSlotReserver> oplogSlotReserver;

        if (opCtx->writesAreReplicated()) {
            invariant(!commitOplogEntryOpTime);
            // When this receiving node is not in a readable state, the cluster time gossiping
            // protocol is not enabled, thus it is necessary to advance it explicitely,
            // so that causal consistency is maintained in these situations.
            VectorClockMutable::get(opCtx)->tickClusterTimeTo(LogicalTime(commitTimestamp));

            // On primary, we reserve an oplog slot before committing the transaction so that no
            // writes that are causally related to the transaction commit enter the oplog at a
            // timestamp earlier than the commit oplog entry.
            oplogSlotReserver.emplace(opCtx);
            commitOplogSlot = oplogSlotReserver->getLastSlot();
            invariant(commitOplogSlot.getTimestamp() >= commitTimestamp,
                      str::stream() << "Commit oplog entry must be greater than or equal to commit "
                                       "timestamp due to causal consistency. commit timestamp: "
                                    << commitTimestamp.toBSON()
                                    << ", commit oplog entry optime: " << commitOplogSlot.toBSON());
        } else {
            // We always expect a non-null commitOplogEntryOpTime to be passed in on secondaries
            // in order to set the finishOpTime.
            invariant(commitOplogEntryOpTime);
        }

        // We must have a lastWriteOpTime set, as that will be used for the prevOpTime on the oplog
        // entry.
        invariant(!o().lastWriteOpTime.isNull());

        auto commitOplogSlotOpTime = commitOplogEntryOpTime.value_or(commitOplogSlot);
        invariant(commitOplogSlotOpTime.getTimestamp() > prepareTimestamp,
                  str::stream() << "Durable timestamp " << commitOplogSlotOpTime.getTimestamp()
                                << " must be strictly greater than the prepare timestamp "
                                << prepareTimestamp);

        // If we are a primary committing a transaction that was split into smaller prepared
        // transactions, cascade the commit.
        auto* splitPrepareManager =
            repl::ReplicationCoordinator::get(opCtx)->getSplitPrepareSessionManager();
        if (opCtx->writesAreReplicated() && splitPrepareManager &&
            splitPrepareManager->isSessionSplit(
                _sessionId(), o().activeTxnNumberAndRetryCounter.getTxnNumber())) {
            _commitSplitPreparedTxnOnPrimary(
                opCtx, splitPrepareManager, commitTimestamp, commitOplogSlot.getTimestamp());
        }

        // If commitOplogEntryOpTime is a nullopt, then we grab the OpTime from commitOplogSlot
        // which will only be set if we are primary. Otherwise, the commitOplogEntryOpTime must
        // have been passed in during secondary oplog application.
        shard_role_details::getRecoveryUnit(opCtx)->setCommitTimestamp(commitTimestamp);
        shard_role_details::getRecoveryUnit(opCtx)->setDurableTimestamp(
            commitOplogSlotOpTime.getTimestamp());
        _commitStorageTransaction(opCtx);

        auto opObserver = opCtx->getServiceContext()->getOpObserver();
        invariant(opObserver);

        // Once the transaction is committed, the oplog entry must be written.
        opObserver->onPreparedTransactionCommit(opCtx, commitOplogSlot, commitTimestamp);

        // transactionOperations may be unavailable if the transaction was recovered from a
        // checkpoint, but that's acceptable because it will only lead to incorrect per transaction
        // metrics.
        auto operationCount = p().transactionOperations.getAllowUnavailable().numOperations();
        auto oplogOperationBytes =
            p().transactionOperations.getAllowUnavailable().getTotalOperationBytes();
        clearOperationsInMemory(opCtx);

        _finishCommitTransaction(opCtx, operationCount, oplogOperationBytes, commitTimestamp);
    } catch (...) {
        // It is illegal for committing a prepared transaction to fail for any reason, other than an
        // invalid command, so we crash instead.
        LOGV2_FATAL_CONTINUE(22526,
                             "Caught exception during commit of prepared transaction",
                             "txnNumber"_attr = opCtx->getTxnNumber(),
                             "lsid"_attr = _sessionId().toBSON(),
                             "error"_attr = exceptionToStatus());
        std::terminate();
    }
}

void TransactionParticipant::Participant::_commitStorageTransaction(OperationContext* opCtx,
                                                                    bool isSplitPreparedTxn) {
    invariant(shard_role_details::getWriteUnitOfWork(opCtx));
    invariant(shard_role_details::getLocker(opCtx)->isRSTLLocked() || isSplitPreparedTxn ||
                  gFeatureFlagIntentRegistration.isEnabled(),
              str::stream() << "isRSTLLocked: "
                            << shard_role_details::getLocker(opCtx)->isRSTLLocked()
                            << ", is split prepared transaction: " << isSplitPreparedTxn);
    try {
        shard_role_details::getWriteUnitOfWork(opCtx)->commit();
    } catch (const ExceptionFor<ErrorCodes::WriteConflict>&) {
        recordWriteConflict(opCtx);
        throw;
    } catch (const ExceptionFor<ErrorCodes::TemporarilyUnavailable>&) {
        recordTemporarilyUnavailableErrors(opCtx);
        throw;
    }
    shard_role_details::setWriteUnitOfWork(opCtx, nullptr);

    // We must clear the recovery unit and locker for the 'config.transactions' and oplog entry
    // writes.
    {
        ClientLock clientLock(opCtx->getClient());
        shard_role_details::setRecoveryUnit(
            opCtx,
            opCtx->getServiceContext()->getStorageEngine()->newRecoveryUnit(),
            WriteUnitOfWork::RecoveryUnitState::kNotInUnitOfWork,
            clientLock);
    }


    shard_role_details::getLocker(opCtx)->unsetMaxLockTimeout();
}

void TransactionParticipant::Participant::_commitSplitPreparedTxnOnPrimary(
    OperationContext* userOpCtx,
    repl::SplitPrepareSessionManager* splitPrepareManager,
    const Timestamp& commitTimestamp,
    const Timestamp& durableTimestamp) noexcept {

    const auto& userSessionId = _sessionId();
    const auto& userTxnNumber = o().activeTxnNumberAndRetryCounter.getTxnNumber();

    for (const auto& sessInfos :
         splitPrepareManager->getSplitSessions(userSessionId, userTxnNumber).get()) {

        if (MONGO_unlikely(hangInCommitSplitPreparedTxnOnPrimary.shouldFail())) {
            LOGV2(
                7369500,
                "transaction - hangInCommitSplitPreparedTxnOnPrimary fail point enabled. Blocking "
                "until fail point is disabled");
            hangInCommitSplitPreparedTxnOnPrimary.pauseWhileSet();
        }

        auto splitClientOwned =
            userOpCtx->getServiceContext()->getService()->makeClient("tempSplitClient");
        auto splitOpCtx = splitClientOwned->makeOperationContext();

        AlternativeClientRegion acr(splitClientOwned);
        std::unique_ptr<MongoDSessionCatalog::Session> checkedOutSession;

        repl::UnreplicatedWritesBlock notReplicated(splitOpCtx.get());
        const auto& session = sessInfos.session;
        {
            auto lk = std::lock_guard(*splitOpCtx->getClient());
            splitOpCtx->setLogicalSessionId(session.getSessionId());
            splitOpCtx->setTxnNumber(session.getTxnNumber());
            splitOpCtx->setInMultiDocumentTransaction();
        }

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(splitOpCtx.get());
        checkedOutSession = mongoDSessionCatalog->checkOutSession(splitOpCtx.get());
        TransactionParticipant::Participant newTxnParticipant =
            TransactionParticipant::get(splitOpCtx.get());
        newTxnParticipant.beginOrContinueTransactionUnconditionally(
            splitOpCtx.get(), {*(splitOpCtx->getTxnNumber())}, boost::none);
        // We cannot throw exceptions in the middle of committing multiple split transactions,
        // and therefore our lock acquisitions cannot be interruptible. We also must set the
        // UninterruptibleLockGuard before unstashTransactionResources because this function
        // can throw when reacquiring locks and tickets.
        UninterruptibleLockGuard noInterrupt(splitOpCtx.get());  // NOLINT
        newTxnParticipant.unstashTransactionResources(splitOpCtx.get(), "commitTransaction");

        BSONObjBuilder builder;
        reportUnstashedState(userOpCtx, &builder);
        LOGV2(10631000,
              "Setting the commit timestamp for a split prepared transaction on primary",
              "unstashed state"_attr = builder.obj());
        shard_role_details::getRecoveryUnit(splitOpCtx.get())->setCommitTimestamp(commitTimestamp);
        shard_role_details::getRecoveryUnit(splitOpCtx.get())
            ->setDurableTimestamp(durableTimestamp);

        {
            // Commit the storage transaction. We do not need to acquire RSTL here since the
            // original transaction is already holding RSTL in IX mode. We also should not
            // try to acquire RSTL again because that could deadlock with stepdown.
            newTxnParticipant._commitStorageTransaction(splitOpCtx.get(),
                                                        /*isSplitPreparedTxn=*/true);
            // transactionOperations may be unavailable if the transaction was recovered from a
            // checkpoint, but that's acceptable because it will only lead to incorrect per
            // transaction metrics.
            auto operationCount =
                newTxnParticipant.p().transactionOperations.getAllowUnavailable().numOperations();
            auto oplogOperationBytes = newTxnParticipant.p()
                                           .transactionOperations.getAllowUnavailable()
                                           .getTotalOperationBytes();
            newTxnParticipant.clearOperationsInMemory(splitOpCtx.get());

            newTxnParticipant._finishCommitTransaction(
                splitOpCtx.get(), operationCount, oplogOperationBytes, commitTimestamp);
        }

        checkedOutSession->checkIn(splitOpCtx.get(), OperationContextSession::CheckInReason::kDone);
    }

    splitPrepareManager->releaseSplitSessions(userSessionId, userTxnNumber);
}

void TransactionParticipant::Participant::_finishCommitTransaction(
    OperationContext* opCtx,
    size_t operationCount,
    size_t oplogOperationBytes,
    Timestamp commitTimestamp) noexcept {
    {
        auto tickSource = opCtx->getServiceContext()->getTickSource();
        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).txnState.transitionTo(TransactionState::kCommitted);
        o(lk).commitTimestamp = commitTimestamp;
        // Features such as the "split prepared transaction" optimization will not attribute
        // transaction metrics to the internal sessions.
        o(lk).transactionMetricsObserver.onCommit(opCtx,
                                                  ServerTransactionsMetrics::get(opCtx),
                                                  tickSource,
                                                  operationCount,
                                                  oplogOperationBytes);

        auto curop = CurOp::get(opCtx);
        o(lk).transactionMetricsObserver.onTransactionOperation(opCtx,
                                                                curop->debug().getAdditiveMetrics(),
                                                                curop->getPrepareReadConflicts(),
                                                                curop->getOperationStorageMetrics(),
                                                                o().txnState.isPrepared());
    }

    // We must clear the recovery unit and locker so any post-transaction writes can run without
    // transactional settings such as a read timestamp.
    _cleanUpTxnResourceOnOpCtx(opCtx, TerminationCause::kCommitted);
}

void TransactionParticipant::Participant::shutdown(OperationContext* opCtx) {
    std::lock_guard<Client> lock(*opCtx->getClient());

    p().inShutdown = true;
    // The stashed RecoveryUnit may hold a dangling pointer to an OperationContext. Make sure we
    // have a valid OperationContext set in the RecoveryUnit when it is destroyed as it is passed
    // to registered rollback handlers.
    if (o(lock).txnResourceStash) {
        o(lock).txnResourceStash->recoveryUnit()->setOperationContext(opCtx);
    }
    o(lock).txnResourceStash = boost::none;
}

APIParameters TransactionParticipant::Participant::getAPIParameters(OperationContext* opCtx) const {
    // If we have are in a retryable write, use the API parameters that the client passed in with
    // the write, instead of the first write's API parameters.
    // TODO (SERVER-106429): Revisit the decision for prepared transactions.
    if (o().txnResourceStash && !o().txnState.isInRetryableWriteMode() &&
        !o().txnState.isPrepared()) {
        return o().txnResourceStash->getAPIParameters();
    }
    return APIParameters::get(opCtx);
}

void TransactionParticipant::Participant::setLastWriteOpTime(OperationContext* opCtx,
                                                             const repl::OpTime& lastWriteOpTime) {
    std::lock_guard<Client> lg(*opCtx->getClient());
    auto& curLastWriteOpTime = o(lg).lastWriteOpTime;
    invariant(lastWriteOpTime.isNull() || lastWriteOpTime > curLastWriteOpTime,
              str::stream() << "current lastWrite opTime: " << curLastWriteOpTime.toString()
                            << ", setting lastWrite opTime to: " << lastWriteOpTime.toString());
    curLastWriteOpTime = lastWriteOpTime;
}

bool TransactionParticipant::Observer::expiredAsOf(Date_t when) const {
    return o().txnState.isInProgress() && o().transactionExpireDate &&
        o().transactionExpireDate < when;
}

Microseconds TransactionParticipant::Observer::getDuration(TickSource* tickSource) const {
    return o().transactionMetricsObserver.getSingleTransactionStats().getDuration(
        tickSource, tickSource->getTicks());
}

void TransactionParticipant::Participant::abortTransaction(OperationContext* opCtx, Status status) {
    if (_isInternalSessionForRetryableWrite() && o().txnState.isCommitted()) {
        // An error occurred while retrying an committed retryable internal transaction should
        // not modify the state of the committed transaction.
        return;
    }

    p().overwrittenStatus = status;
    // Normally, absence of a transaction resource stash indicates an inactive transaction.
    // However, in the case of a failed "unstash", an active transaction may exist without a stash
    // and be killed externally.  In that case, the opCtx will not have a transaction number.
    if (o().txnResourceStash || !opCtx->getTxnNumber()) {
        // Aborting an inactive transaction.
        _abortTransactionOnSession(opCtx);
    } else if (o().txnState.isPrepared()) {
        _abortActivePreparedTransaction(opCtx);
    } else {
        _abortActiveTransaction(opCtx, TransactionState::kInProgress);
    }
}

void TransactionParticipant::Participant::_abortActivePreparedTransaction(OperationContext* opCtx) {
    // TODO SERVER-58243: evaluate whether this is safe or whether acquiring the lock can block.
    AllowLockAcquisitionOnTimestampedUnitOfWork allowLockAcquisition(
        shard_role_details::getLocker(opCtx));

    // Re-acquire the RSTL to prevent state transitions while aborting the transaction. Since the
    // transaction was prepared, we dropped it on preparing the transaction.
    boost::optional<rss::consensus::IntentGuard> txnGuard;
    if (gFeatureFlagIntentRegistration.isEnabled()) {
        uassert(ErrorCodes::NotWritablePrimary,
                "Not primary so we cannot abort a prepared transaction",
                rss::consensus::IntentRegistry::get(opCtx->getServiceContext())
                        .canDeclareIntent(rss::consensus::IntentRegistry::Intent::Write, opCtx) ||
                    !opCtx->writesAreReplicated());
        txnGuard.emplace(rss::consensus::IntentRegistry::Intent::BlockingWrite, opCtx);
    }
    repl::ReplicationStateTransitionLockGuard rstl(opCtx, MODE_IX);

    // Prepared transactions cannot hold the RSTL, or else they will deadlock with state
    // transitions. If we do not abort the transaction we must unlock the RSTL explicitly so two
    // phase locking doesn't hold onto it. Unlocking the RSTL may be a noop if it's already
    // unlocked.
    ON_BLOCK_EXIT([&] { shard_role_details::getLocker(opCtx)->unlockRSTLforPrepare(); });

    if (opCtx->writesAreReplicated()) {
        auto replCoord = repl::ReplicationCoordinator::get(opCtx);
        uassert(ErrorCodes::NotWritablePrimary,
                "Not primary so we cannot abort a prepared transaction",
                replCoord->canAcceptWritesForDatabase(opCtx, DatabaseName::kAdmin));
    }

    _abortActiveTransaction(opCtx, TransactionState::kPrepared);
}

void TransactionParticipant::Participant::_abortActiveTransaction(
    OperationContext* opCtx, TransactionState::StateSet expectedStates) {
    invariant(!o().txnResourceStash);
    auto& rss = rss::ReplicatedStorageService::get(opCtx);
    auto* splitPrepareManager =
        repl::ReplicationCoordinator::get(opCtx)->getSplitPrepareSessionManager();
    // TODO (SLS-2079): Determine how to handle split prepared transactions.
    bool haveSplitPreparedTxns = rss.getPersistenceProvider().supportsCrossShardTransactions() &&
        opCtx->writesAreReplicated() && splitPrepareManager &&
        splitPrepareManager->isSessionSplit(_sessionId(),
                                            o().activeTxnNumberAndRetryCounter.getTxnNumber());

    if (!o().txnState.isInRetryableWriteMode()) {
        std::lock_guard<Client> lk(*opCtx->getClient());
        auto curop = CurOp::get(opCtx);
        o(lk).transactionMetricsObserver.onTransactionOperation(opCtx,
                                                                curop->debug().getAdditiveMetrics(),
                                                                curop->getPrepareReadConflicts(),
                                                                curop->getOperationStorageMetrics(),
                                                                o().txnState.isPrepared());
    }

    auto opObserver = opCtx->getServiceContext()->getOpObserver();
    invariant(opObserver);

    const bool needToWriteAbortEntry = opCtx->writesAreReplicated() && p().needToWriteAbortEntry;
    if (needToWriteAbortEntry) {
        // We reserve an oplog slot before aborting the transaction so that no writes that are
        // causally related to the transaction abort enter the oplog at a timestamp earlier than the
        // abort oplog entry.
        OplogSlotReserver oplogSlotReserver(opCtx);

        if (gFeatureFlagPreparedTransactionsPreciseCheckpoints.isEnabled() &&
            o().txnState.isPrepared()) {
            // TODO SERVER-113735: Revisit this for split transactions aborting after step up.
            const auto rollbackTimestamp = oplogSlotReserver.getLastSlot().getTimestamp();
            invariant(rollbackTimestamp > o().prepareOpTime.getTimestamp(),
                      str::stream() << "Rollback timestamp " << rollbackTimestamp
                                    << " must be strictly greater than the prepare timestamp "
                                    << o().prepareOpTime.getTimestamp());
            shard_role_details::getRecoveryUnit(opCtx)->setRollbackTimestamp(rollbackTimestamp);
        }

        // If we are a primary aborting a transaction that was split into smaller prepared
        // transactions, cascade the abort.
        if (haveSplitPreparedTxns) {
            _abortSplitPreparedTxnOnPrimary(opCtx, splitPrepareManager);
        }

        // Clean up the transaction resources on the opCtx even if the transaction resources on the
        // session were not aborted. This actually aborts the storage-transaction.
        _cleanUpTxnResourceOnOpCtx(opCtx, TerminationCause::kAborted);

        try {
            // If we need to write an abort oplog entry, this function can no longer be interrupted.
            UninterruptibleLockGuard noInterrupt(opCtx);  // NOLINT.

            // Write the abort oplog entry. This must be done after aborting the storage
            // transaction, so that the lock state is reset, and there is no max lock timeout on the
            // locker.
            opObserver->onTransactionAbort(opCtx, oplogSlotReserver.getLastSlot());

            _finishAbortingActiveTransaction(opCtx, expectedStates);
        } catch (...) {
            // It is illegal for aborting a transaction that must write an abort oplog entry to fail
            // after aborting the storage transaction, so we crash instead.
            LOGV2_FATAL_CONTINUE(
                22527,
                "Caught exception during abort of transaction that must write abort oplog "
                "entry",
                "txnNumber"_attr = opCtx->getTxnNumber(),
                "lsid"_attr = _sessionId().toBSON(),
                "error"_attr = exceptionToStatus());
            std::terminate();
        }
    } else {
        // Clean up the transaction resources on the opCtx even if the transaction resources on the
        // session were not aborted. This actually aborts the storage-transaction.
        //
        // These functions are allowed to throw. We are not writing an oplog entry, so the only risk
        // is not cleaning up some internal TransactionParticipant state, updating metrics, or
        // logging the end of the transaction. That will either be cleaned up in the
        // ServiceEntryPoint's abortGuard or when the next transaction begins.
        invariant(!haveSplitPreparedTxns);
        _cleanUpTxnResourceOnOpCtx(opCtx, TerminationCause::kAborted);
        opObserver->onTransactionAbort(opCtx, boost::none);
        _finishAbortingActiveTransaction(opCtx, expectedStates);
    }
}

void TransactionParticipant::Participant::_abortSplitPreparedTxnOnPrimary(
    OperationContext* userOpCtx, repl::SplitPrepareSessionManager* splitPrepareManager) noexcept {

    const auto& userSessionId = _sessionId();
    const auto& userTxnNumber = o().activeTxnNumberAndRetryCounter.getTxnNumber();

    // If there are split prepared sessions, it must be because this transaction was prepared
    // via an oplog entry applied as a secondary.
    for (const repl::SplitSessionInfo& sessionInfo :
         splitPrepareManager->getSplitSessions(userSessionId, userTxnNumber).get()) {

        auto splitClientOwned =
            userOpCtx->getServiceContext()->getService()->makeClient("tempSplitClient");
        auto splitOpCtx = splitClientOwned->makeOperationContext();

        AlternativeClientRegion acr(splitClientOwned);
        std::unique_ptr<MongoDSessionCatalog::Session> checkedOutSession;

        repl::UnreplicatedWritesBlock notReplicated(splitOpCtx.get());
        {
            auto lk = std::lock_guard(*splitOpCtx->getClient());
            splitOpCtx->setLogicalSessionId(sessionInfo.session.getSessionId());
            splitOpCtx->setTxnNumber(sessionInfo.session.getTxnNumber());
            splitOpCtx->setInMultiDocumentTransaction();
        }

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(splitOpCtx.get());
        checkedOutSession = mongoDSessionCatalog->checkOutSession(splitOpCtx.get());

        TransactionParticipant::Participant newTxnParticipant =
            TransactionParticipant::get(splitOpCtx.get());
        newTxnParticipant.beginOrContinueTransactionUnconditionally(
            splitOpCtx.get(), {*(splitOpCtx->getTxnNumber())}, boost::none);

        // We cannot throw exceptions in the middle of aborting multiple split transactions,
        // and therefore our lock acquisitions cannot be interruptible. We also must set the
        // UninterruptibleLockGuard before unstashTransactionResources because this function
        // can throw when reacquiring locks and tickets.
        UninterruptibleLockGuard noInterrupt(splitOpCtx.get());  // NOLINT
        newTxnParticipant.unstashTransactionResources(splitOpCtx.get(), "abortTransaction");

        {
            // Abort the storage transaction. We do not need to acquire RSTL here since the
            // original transaction is already holding RSTL in IX mode. We also should not
            // try to acquire RSTL again because that could deadlock with stepdown.
            newTxnParticipant._cleanUpTxnResourceOnOpCtx(
                splitOpCtx.get(), TerminationCause::kAborted, /*isSplitPreparedTxn=*/true);
            newTxnParticipant._finishAbortingActiveTransaction(splitOpCtx.get(),
                                                               TransactionState::kPrepared);
        }

        checkedOutSession->checkIn(splitOpCtx.get(), OperationContextSession::CheckInReason::kDone);
    }

    splitPrepareManager->releaseSplitSessions(userSessionId,
                                              o().activeTxnNumberAndRetryCounter.getTxnNumber());
}

void TransactionParticipant::Participant::_finishAbortingActiveTransaction(
    OperationContext* opCtx, TransactionState::StateSet expectedStates) {
    // Only abort the transaction in session if it's in expected states.
    // When the state of active transaction on session is not expected, it means another
    // thread has already aborted the transaction on session.
    if (o().txnState.isInSet(expectedStates)) {
        invariant(opCtx->getTxnNumber() == o().activeTxnNumberAndRetryCounter.getTxnNumber());
        _abortTransactionOnSession(opCtx);
    } else if (opCtx->getTxnNumber() == o().activeTxnNumberAndRetryCounter.getTxnNumber()) {
        if (o().txnState.isInRetryableWriteMode()) {
            // The active transaction is not a multi-document transaction.
            invariant(!shard_role_details::getWriteUnitOfWork(opCtx));
            return;
        }

        // Cannot abort these states unless they are specified in expectedStates explicitly.
        const auto unabortableStates = TransactionState::kPrepared  //
            | TransactionState::kCommitted;                         //
        invariant(!o().txnState.isInSet(unabortableStates),
                  str::stream() << "Cannot abort transaction in " << o().txnState);
    } else {
        // If _activeTxnNumber is higher than ours, it means the transaction is already aborted.
        invariant(o().txnState.isInSet(TransactionState::kNone |
                                       TransactionState::kAbortedWithoutPrepare |
                                       TransactionState::kAbortedWithPrepare |
                                       TransactionState::kExecutedRetryableWrite),
                  str::stream() << "actual state: " << o().txnState);
    }
}

void TransactionParticipant::Participant::_abortTransactionOnSession(OperationContext* opCtx) {
    const auto tickSource = opCtx->getServiceContext()->getTickSource();

    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        o(lk).transactionMetricsObserver.onAbort(
            opCtx, ServerTransactionsMetrics::get(opCtx->getServiceContext()), tickSource);
    }

    if (o().txnResourceStash) {
        auto lockStats = o().txnResourceStash->locker()->getLockerInfo(boost::none).stats;
        _logSlowTransaction(opCtx,
                            &lockStats,
                            TerminationCause::kAborted,
                            o().txnResourceStash->getAPIParameters(),
                            o().txnResourceStash->getReadConcernArgs());
    }

    const auto nextState = o().txnState.isPrepared() ? TransactionState::kAbortedWithPrepare
                                                     : TransactionState::kAbortedWithoutPrepare;

    std::unique_lock<Client> lk(*opCtx->getClient());
    if (o().txnResourceStash &&
        shard_role_details::getRecoveryUnit(opCtx)->getNoEvictionAfterCommitOrRollback()) {
        o(lk).txnResourceStash->setNoEvictionAfterCommitOrRollback();
    }

    _resetRetryableWriteState(lk);
    _resetTransactionStateAndUnlock(&lk, opCtx, nextState);
}

void TransactionParticipant::Participant::_cleanUpTxnResourceOnOpCtx(
    OperationContext* opCtx, TerminationCause terminationCause, bool isSplitPreparedTxn) {
    // Log the transaction if its duration is longer than the slowMS command threshold.
    auto lockStats = shard_role_details::getLocker(opCtx)
                         ->getLockerInfo(CurOp::get(*opCtx)->getLockStatsBase())
                         .stats;
    _logSlowTransaction(opCtx,
                        &lockStats,
                        terminationCause,
                        APIParameters::get(opCtx),
                        repl::ReadConcernArgs::get(opCtx));

    // Reset the WUOW. We should be able to abort empty transactions that don't have WUOW.
    if (shard_role_details::getWriteUnitOfWork(opCtx)) {
        // There are two cases that are legal to abort a unit of work without RSTL:
        // 1. We are aborting a split prepared transaction, in which case the RSTL is held by
        //    the original prepared transaction.
        // 2. We have failed trying to get the initial global lock, in which case we will have
        //    a WriteUnitOfWork but not have allocated the storage transaction.
        invariant(shard_role_details::getLocker(opCtx)->isRSTLLocked() || isSplitPreparedTxn ||
                      !shard_role_details::getRecoveryUnit(opCtx)->isActive() ||
                      gFeatureFlagIntentRegistration.isEnabled(),
                  str::stream() << "isRSTLLocked: "
                                << shard_role_details::getLocker(opCtx)->isRSTLLocked()
                                << ", is split prepared transaction: " << isSplitPreparedTxn
                                << ", recovery unit state: "
                                << RecoveryUnit::toString(
                                       shard_role_details::getRecoveryUnit(opCtx)->getState()));
        shard_role_details::setWriteUnitOfWork(opCtx, nullptr);
    }

    // We must clear the recovery unit and locker so any post-transaction writes can run without
    // transactional settings such as a read timestamp.
    {
        ClientLock clientLock(opCtx->getClient());
        shard_role_details::setRecoveryUnit(
            opCtx,
            opCtx->getServiceContext()->getStorageEngine()->newRecoveryUnit(),
            WriteUnitOfWork::RecoveryUnitState::kNotInUnitOfWork,
            clientLock);
    }


    shard_role_details::getLocker(opCtx)->unsetMaxLockTimeout();
    invariant(UncommittedCatalogUpdates::get(opCtx).isEmpty());
}

void TransactionParticipant::Participant::_checkIsCommandValidWithTxnState(
    const TxnNumberAndRetryCounter& requestTxnNumberAndRetryCounter,
    const std::string& cmdName) const {
    uassertStatusOK(
        p().overwrittenStatus.withContext(requestTxnNumberAndRetryCounter.toBSON().toString()));

    uassert(ErrorCodes::NoSuchTransaction,
            str::stream() << "Transaction with " << requestTxnNumberAndRetryCounter.toBSON()
                          << " has been aborted.",
            !o().txnState.isAborted());

    // Cannot change committed transaction but allow retrying:
    // - commitTransaction command.
    // - any command if the transaction is an internal transaction for retryable writes.
    uassert(ErrorCodes::TransactionCommitted,
            str::stream() << "Transaction with " << requestTxnNumberAndRetryCounter.toBSON()
                          << " has been committed.",
            !o().txnState.isCommitted() || cmdName == "commitTransaction" ||
                _isInternalSessionForRetryableWrite());

    // Disallow operations other than abort, prepare or commit on a prepared transaction
    uassert(ErrorCodes::PreparedTransactionInProgress,
            str::stream() << "Cannot call any operation other than abort, prepare or commit on"
                          << " a prepared transaction",
            !o().txnState.isPrepared() ||
                preparedTxnCmdAllowlist.find(cmdName) != preparedTxnCmdAllowlist.cend());
}

BSONObj TransactionParticipant::Observer::reportStashedState(OperationContext* opCtx) const {
    BSONObjBuilder builder;
    reportStashedState(opCtx, &builder);
    return builder.obj();
}

void TransactionParticipant::Observer::reportStashedState(OperationContext* opCtx,
                                                          BSONObjBuilder* builder) const {
    if (o().txnResourceStash && o().txnResourceStash->locker()) {
        auto lockerInfo = o().txnResourceStash->locker()->getLockerInfo(boost::none);
        invariant(o().activeTxnNumberAndRetryCounter.getTxnNumber() != kUninitializedTxnNumber);
        builder->append("type", "idleSession");
        builder->append("host", prettyHostNameAndPort(opCtx->getClient()->getLocalPort()));
        builder->append("desc", "inactive transaction");

        const auto& lastClientInfo =
            o().transactionMetricsObserver.getSingleTransactionStats().getLastClientInfo();
        builder->append("client", lastClientInfo.clientHostAndPort);
        builder->append("connectionId", lastClientInfo.connectionId);
        builder->append("appName", lastClientInfo.appName);
        builder->append("clientMetadata", lastClientInfo.clientMetadata);

        {
            BSONObjBuilder lsid(builder->subobjStart("lsid"));
            _sessionId().serialize(&lsid);
        }

        BSONObjBuilder transactionBuilder;
        _reportTransactionStats(
            opCtx, &transactionBuilder, o().txnResourceStash->getReadConcernArgs());

        builder->append("transaction", transactionBuilder.obj());
        builder->append("waitingForLock", false);
        builder->append("active", false);

        fillLockerInfo(lockerInfo, *builder);
    }
}

void TransactionParticipant::Observer::reportUnstashedState(OperationContext* opCtx,
                                                            BSONObjBuilder* builder) const {
    // The Client mutex must be held when calling this function, so it is safe to access the state
    // of the TransactionParticipant.
    if (!o().txnResourceStash) {
        BSONObjBuilder transactionBuilder;
        _reportTransactionStats(opCtx, &transactionBuilder, o().readConcernArgs);
        builder->append("transaction", transactionBuilder.obj());
    }
}

boost::optional<LogicalTime>
TransactionParticipant::Observer::getPlacementConflictTimeForNonSnapshotReadConcern() const {
    if (!o().transactionRuntimeContext.has_value()) {
        return boost::none;
    }
    return o().transactionRuntimeContext->getPlacementConflictTime();
}

std::span<const DatabaseName> TransactionParticipant::Observer::getDatabasesCreatedAtTopRouter()
    const {
    if (!o().transactionRuntimeContext.has_value()) {
        return {};
    }
    const auto& v = o().transactionRuntimeContext->getCreatedDatabases();
    return std::span<const DatabaseName>(v);
}

std::string TransactionParticipant::TransactionState::toString(StateFlag state) {
    switch (state) {
        case TransactionParticipant::TransactionState::kNone:
            return "TxnState::None";
        case TransactionParticipant::TransactionState::kInProgress:
            return "TxnState::InProgress";
        case TransactionParticipant::TransactionState::kPrepared:
            return "TxnState::Prepared";
        case TransactionParticipant::TransactionState::kCommitted:
            return "TxnState::Committed";
        case TransactionParticipant::TransactionState::kAbortedWithoutPrepare:
            return "TxnState::AbortedWithoutPrepare";
        case TransactionParticipant::TransactionState::kAbortedWithPrepare:
            return "TxnState::AbortedAfterPrepare";
        case TransactionParticipant::TransactionState::kExecutedRetryableWrite:
            return "TxnState::ExecutedRetryableWrite";
    }
    MONGO_UNREACHABLE;
}

bool TransactionParticipant::TransactionState::_isLegalTransition(StateFlag oldState,
                                                                  StateFlag newState) {
    switch (oldState) {
        case kNone:
            switch (newState) {
                case kNone:
                case kInProgress:
                case kExecutedRetryableWrite:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
        case kInProgress:
            switch (newState) {
                case kNone:
                case kPrepared:
                case kCommitted:
                case kAbortedWithoutPrepare:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
        case kPrepared:
            switch (newState) {
                case kAbortedWithPrepare:
                case kCommitted:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
        case kCommitted:
            switch (newState) {
                case kNone:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
        case kAbortedWithoutPrepare:
            switch (newState) {
                case kNone:
                case kInProgress:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
        case kAbortedWithPrepare:
            switch (newState) {
                case kNone:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
        case kExecutedRetryableWrite:
            switch (newState) {
                case kNone:
                    return true;
                default:
                    return false;
            }
            MONGO_UNREACHABLE;
    }
    MONGO_UNREACHABLE;
}

void TransactionParticipant::TransactionState::transitionTo(StateFlag newState,
                                                            TransitionValidation shouldValidate) {
    if (shouldValidate == TransitionValidation::kValidateTransition) {
        invariant(TransactionState::_isLegalTransition(_state, newState),
                  str::stream() << "Current state: " << toString(_state)
                                << ", Illegal attempted next state: " << toString(newState));
    }

    // If we are transitioning out of prepare, fulfill and reset the exit prepare promise.
    if (isPrepared()) {
        invariant(_exitPreparePromise);
        _exitPreparePromise->emplaceValue();
        _exitPreparePromise.reset();
    }

    _state = newState;

    // If we have transitioned into prepare, initialize the exit prepare promise so other threads
    // can wait for the participant to transition out of prepare.
    if (isPrepared()) {
        invariant(!_exitPreparePromise);
        _exitPreparePromise.emplace();
    }

    if (isOpen() && !_completionPromise) {
        // If we have transitioned into the in progress or prepare state, initialize the commit or
        // abort promise so other threads can wait for the participant to commit or abort.
        _completionPromise.emplace();
    } else if (!isOpen() && _completionPromise) {
        // If we have transitioned into the commited or aborted or none state, fulfill and reset the
        // commit or abort promise. If the state transition is caused by a refresh, the promise is
        // expected to have not been initialized and no work is required.
        _completionPromise->emplaceValue();
        _completionPromise.reset();
    }
}

void TransactionParticipant::Observer::_reportTransactionStats(
    OperationContext* opCtx,
    BSONObjBuilder* builder,
    const repl::ReadConcernArgs& readConcernArgs) const {
    const auto tickSource = opCtx->getServiceContext()->getTickSource();
    o().transactionMetricsObserver.getSingleTransactionStats().report(
        builder, readConcernArgs, tickSource, tickSource->getTicks());
}

void TransactionParticipant::Participant::_transactionInfoForLog(
    OperationContext* opCtx,
    const SingleThreadedLockStats* lockStats,
    TerminationCause terminationCause,
    APIParameters apiParameters,
    repl::ReadConcernArgs readConcernArgs,
    logv2::DynamicAttributes& attrs) const {
    invariant(lockStats);

    // User specified transaction parameters.
    BSONObjBuilder parametersBuilder;

    BSONObjBuilder lsidBuilder(parametersBuilder.subobjStart("lsid"));
    _sessionId().serialize(&lsidBuilder);
    lsidBuilder.doneFast();

    parametersBuilder.append("txnNumber", o().activeTxnNumberAndRetryCounter.getTxnNumber());
    parametersBuilder.append("txnRetryCounter",
                             *o().activeTxnNumberAndRetryCounter.getTxnRetryCounter());
    parametersBuilder.append("autocommit", p().autoCommit ? *p().autoCommit : true);
    apiParameters.appendInfo(&parametersBuilder);
    readConcernArgs.appendInfo(&parametersBuilder);

    attrs.add("parameters", parametersBuilder.obj());

    const auto& singleTransactionStats = o().transactionMetricsObserver.getSingleTransactionStats();

    attrs.addDeepCopy("readTimestamp", singleTransactionStats.getReadTimestamp().toString());

    singleTransactionStats.getOpDebug()->getAdditiveMetrics().report(&attrs);

    const auto& storageMetrics = singleTransactionStats.getTransactionStorageMetrics();
    attrs.add("writeConflicts", storageMetrics.writeConflicts.loadRelaxed());

    attrs.add("prepareReadConflicts", singleTransactionStats.getPrepareReadConflicts());

    std::string_view terminationCauseString =
        terminationCause == TerminationCause::kCommitted ? "committed" : "aborted";
    attrs.add("terminationCause", terminationCauseString);

    const auto tickSource = opCtx->getServiceContext()->getTickSource();
    const auto curTick = tickSource->getTicks();

    attrs.add("timeActive", singleTransactionStats.getTimeActiveMicros(tickSource, curTick));
    attrs.add("timeInactive", singleTransactionStats.getTimeInactiveMicros(tickSource, curTick));

    // Number of yields is always 0 in multi-document transactions, but it is included mainly to
    // match the format with other slow operation logging messages.
    attrs.add("numYields", 0);
    // Aggregate lock statistics.

    BSONObjBuilder locks;
    lockStats->report(&locks);
    attrs.add("locks", locks.obj());

    if (singleTransactionStats.getOpDebug()->storageStats)
        attrs.add("storage", singleTransactionStats.getOpDebug()->storageStats->toBSON());

    // It is possible for a slow transaction to have aborted in the prepared state if an
    // exception was thrown before prepareTransaction succeeds.
    const auto totalPreparedDuration = durationCount<Microseconds>(
        singleTransactionStats.getPreparedDuration(tickSource, curTick));
    const bool txnWasPrepared = totalPreparedDuration > 0;
    attrs.add("wasPrepared", txnWasPrepared);
    if (txnWasPrepared) {
        attrs.add("totalPreparedDuration", Microseconds(totalPreparedDuration));
        attrs.add("prepareOpTime", o().prepareOpTime);
    }

    attrs.add("queues", singleTransactionStats.getQueueStats().toBson());

    if (p().recoveredFromPreciseCheckpointRequiresOplogScan) {
        attrs.add("recoveredFromPreciseCheckpoint", true);
    }

    // Total duration of the transaction.
    attrs.add("duration",
              duration_cast<Milliseconds>(singleTransactionStats.getDuration(tickSource, curTick)));
}

void TransactionParticipant::Participant::_logSlowTransaction(
    OperationContext* opCtx,
    const SingleThreadedLockStats* lockStats,
    TerminationCause terminationCause,
    APIParameters apiParameters,
    repl::ReadConcernArgs readConcernArgs) {
    // Only log multi-document transactions.
    if (!o().txnState.isInRetryableWriteMode()) {
        const auto tickSource = opCtx->getServiceContext()->getTickSource();
        const auto opDuration = duration_cast<Milliseconds>(
            o().transactionMetricsObserver.getSingleTransactionStats().getDuration(
                tickSource, tickSource->getTicks()));

        if (shouldLogSlowOpWithSampling(opCtx,
                                        logv2::LogComponent::kTransaction,
                                        opDuration,
                                        Milliseconds(serverGlobalParams.slowMS.load()))
                .first) {
            logv2::DynamicAttributes attrs;
            _transactionInfoForLog(
                opCtx, lockStats, terminationCause, apiParameters, readConcernArgs, attrs);
            LOGV2_OPTIONS(51802, {logv2::LogComponent::kTransaction}, "transaction", attrs);
        }
    }
}

void TransactionParticipant::Participant::_setNewTxnNumberAndRetryCounter(
    OperationContext* opCtx, const TxnNumberAndRetryCounter& txnNumberAndRetryCounter) {
    uassert(ErrorCodes::PreparedTransactionInProgress,
            "Cannot change transaction number while the session has a prepared transaction",
            !o().txnState.isInSet(TransactionState::kPrepared));

    LOGV2_FOR_TRANSACTION(23984,
                          4,
                          "New transaction started",
                          "txnNumberAndRetryCounter"_attr = txnNumberAndRetryCounter,
                          "lsid"_attr = _sessionId(),
                          "apiParameters"_attr = APIParameters::get(opCtx).toBSON());

    // Abort the existing transaction if it's not prepared, committed, or aborted.
    if (o().txnState.isInProgress()) {
        _abortTransactionOnSession(opCtx);
    }
    // If txnNumber ordering applies, abort any child transactions with a lesser txnNumber.
    auto clientTxnNumber = getClientTxnNumber(txnNumberAndRetryCounter);
    if (clientTxnNumber.has_value()) {
        getRetryableWriteTransactionParticipantCatalog(opCtx).abortSupersededTransactions(
            opCtx, *clientTxnNumber);
    }

    std::unique_lock<Client> lk(*opCtx->getClient());
    o(lk).activeTxnNumberAndRetryCounter = txnNumberAndRetryCounter;
    o(lk).lastWriteOpTime = repl::OpTime();

    // Reset the retryable writes state
    _resetRetryableWriteState(lk);

    // Reset the transactions metrics
    o(lk).transactionMetricsObserver.resetSingleTransactionStats(txnNumberAndRetryCounter);

    // Reset the transactional state
    _resetTransactionStateAndUnlock(&lk, opCtx, TransactionState::kNone);

    invariant(!lk);
    if (isParentSessionId(_sessionId())) {
        // Only observe parent sessions because retryable transactions begin the same txnNumber on
        // their parent session.
        OperationContextSession::observeNewTxnNumberStarted(
            opCtx,
            _sessionId(),
            {txnNumberAndRetryCounter.getTxnNumber(), SessionCatalog::Provenance::kParticipant});
    }
}

void RetryableWriteTransactionParticipantCatalog::addParticipant(
    const TransactionParticipant::Participant& participant) {
    invariant(participant.o().isValid);

    const auto txnNumber = participant._activeRetryableWriteTxnNumber();
    invariant(*txnNumber >= _activeTxnNumber);

    if (txnNumber > _activeTxnNumber) {
        reset();
        _activeTxnNumber = *txnNumber;
    }
    if (auto it = _participants.find(participant._sessionId()); it != _participants.end()) {
        invariant(it->second._tp == participant._tp);
    } else {
        _participants.emplace(participant._sessionId(), participant);
    }
}

void RetryableWriteTransactionParticipantCatalog::reset() {
    _activeTxnNumber = kUninitializedTxnNumber;
    _participants.clear();
    _hasSeenIncomingConflictingRetryableTransaction = false;
}

void RetryableWriteTransactionParticipantCatalog::markAsValid() {
    invariant(std::all_of(_participants.begin(), _participants.end(), [](const auto& it) {
        return it.second.o().isValid;
    }));
    _isValid = true;
}

void RetryableWriteTransactionParticipantCatalog::invalidate() {
    reset();
    _isValid = false;
}

bool RetryableWriteTransactionParticipantCatalog::isValid() const {
    return _isValid && std::all_of(_participants.begin(), _participants.end(), [](const auto& it) {
               return it.second.o().isValid;
           });
}

void RetryableWriteTransactionParticipantCatalog::checkForConflictingInternalTransactions(
    OperationContext* opCtx,
    TxnNumber incomingClientTxnNumber,
    const TxnNumberAndRetryCounter& incomingTxnNumberAndRetryCounter) {
    invariant(isValid());

    for (auto&& it : _participants) {
        auto& sessionId = it.first;
        auto& txnParticipant = it.second;

        if (sessionId == opCtx->getLogicalSessionId() ||
            !txnParticipant._isInternalSessionForRetryableWrite()) {
            continue;
        }

        if (!txnParticipant.transactionIsOpen()) {
            // The transaction isn't open, so it can't conflict with an incoming transaction.
            continue;
        }

        auto clientTxnNumber =
            txnParticipant.getClientTxnNumber(txnParticipant.getActiveTxnNumberAndRetryCounter());
        invariant(clientTxnNumber.has_value());
        if (*clientTxnNumber < incomingClientTxnNumber) {
            // To match the behavior of client transactions when a logically earlier prepared
            // transaction is in progress, throw an error to block the new transaction until the
            // earlier one exists prepare.
            uassert(ErrorCodes::RetryableTransactionInProgress,
                    "Operation conflicts with an earlier retryable transaction in prepare",
                    !txnParticipant.transactionIsPrepared());

            // Otherwise skip this transaction because it will be aborted when this one begins.
            continue;
        }

        if (!_hasSeenIncomingConflictingRetryableTransaction &&
            txnParticipant.transactionIsInProgress()) {
            // Only abort when the transaction is in progress since other states may not be safe,
            // e.g. prepare.
            _hasSeenIncomingConflictingRetryableTransaction = true;
            txnParticipant._abortTransactionOnSession(opCtx);
        } else {
            uassert(
                ErrorCodes::RetryableTransactionInProgress,
                str::stream() << "Cannot run operation with session id "
                              << opCtx->getLogicalSessionId() << " and transaction number "
                              << incomingTxnNumberAndRetryCounter.getTxnNumber()
                              << " because it conflicts with an active operation with session id "
                              << sessionId << " and transaction number "
                              << txnParticipant.getActiveTxnNumberAndRetryCounter().getTxnNumber()
                              << " in state " << txnParticipant.o().txnState,
                !txnParticipant.transactionIsOpen());
        }
    }
}

void RetryableWriteTransactionParticipantCatalog::abortSupersededTransactions(
    OperationContext* opCtx, TxnNumber incomingClientTxnNumber) {
    if (!isValid()) {
        // This was called while refreshing from storage or applying ops on a secondary, so skip it.
        return;
    }

    for (auto&& it : _participants) {
        auto& sessionId = it.first;
        auto& txnParticipant = it.second;

        if (sessionId == opCtx->getLogicalSessionId() ||
            !txnParticipant._isInternalSessionForRetryableWrite()) {
            continue;
        }

        // We should never try to abort a prepared transaction. We should have earlier thrown either
        // RetryableTransactionInProgress or PreparedTransactionInProgress.
        invariant(!txnParticipant.transactionIsPrepared(),
                  str::stream() << "Transaction on session " << sessionId
                                << " unexpectedly in prepare");

        auto clientTxnNumber =
            txnParticipant.getClientTxnNumber(txnParticipant.getActiveTxnNumberAndRetryCounter());
        invariant(clientTxnNumber.has_value());
        if (*clientTxnNumber < incomingClientTxnNumber &&
            txnParticipant.transactionIsInProgress()) {
            txnParticipant._abortTransactionOnSession(opCtx);
        }
    }
}

void TransactionParticipant::Participant::refreshFromStorageIfNeeded(OperationContext* opCtx) {
    return _refreshFromStorageIfNeeded(opCtx, true);
}

void TransactionParticipant::Participant::refreshFromStorageIfNeededNoOplogEntryFetch(
    OperationContext* opCtx) {
    return _refreshFromStorageIfNeeded(opCtx, false);
}

void TransactionParticipant::Participant::_refreshFromStorageIfNeeded(OperationContext* opCtx,
                                                                      bool fetchOplogEntries) {
    _refreshSelfFromStorageIfNeeded(opCtx, fetchOplogEntries);
    if (!_isInternalSessionForNonRetryableWrite()) {
        // Internal sessions for non-retryable writes only support transactions and those
        // transactions are not retryable or related to the retryable write or transaction the
        // original sessions that those writes run in, so there is no need to do a cross-session
        // refresh.
        _refreshActiveTransactionParticipantsFromStorageIfNeeded(opCtx, fetchOplogEntries);
    }
}

void TransactionParticipant::Participant::_refreshSelfFromStorageIfNeeded(OperationContext* opCtx,
                                                                          bool fetchOplogEntries) {
    invariant(!opCtx->getClient()->isInDirectClient());
    invariant(!shard_role_details::getLocker(opCtx)->isLocked());

    if (o().isValid) {
        return;
    }

    auto activeTxnHistory = fetchActiveTransactionHistory(opCtx, _sessionId(), fetchOplogEntries);
    const auto& lastTxnRecord = activeTxnHistory.lastTxnRecord;
    if (lastTxnRecord) {
        std::lock_guard<Client> lg(*opCtx->getClient());
        o(lg).activeTxnNumberAndRetryCounter.setTxnNumber(lastTxnRecord->getTxnNum());
        o(lg).activeTxnNumberAndRetryCounter.setTxnRetryCounter([&] {
            if (lastTxnRecord->getState()) {
                if (lastTxnRecord->getTxnRetryCounter().has_value()) {
                    return *lastTxnRecord->getTxnRetryCounter();
                }
                return 0;
            }
            return kUninitializedTxnRetryCounter;
        }());
        o(lg).lastWriteOpTime = lastTxnRecord->getLastWriteOpTime();
        o(lg).affectedNamespaces = std::move(activeTxnHistory.affectedNamespaces);
        // A recovered prepared transaction with retryable write history should always be
        // invalidated on check-in, which should already reset this field, but since we're
        // re-writing it anyway, use setAvailable to guarantee it becomes available.
        p().activeTxnCommittedStatements.setAvailable(
            std::move(activeTxnHistory.committedStatements));
        o(lg).commitTimestamp = activeTxnHistory.commitTimestamp;
        o(lg).hasIncompleteHistory = activeTxnHistory.hasIncompleteHistory;

        if (!lastTxnRecord->getState()) {
            o(lg).txnState.transitionTo(
                TransactionState::kExecutedRetryableWrite,
                TransactionState::TransitionValidation::kRelaxTransitionValidation);
        } else {
            switch (*lastTxnRecord->getState()) {
                case DurableTxnStateEnum::kCommitted:
                    o(lg).txnState.transitionTo(
                        TransactionState::kCommitted,
                        TransactionState::TransitionValidation::kRelaxTransitionValidation);
                    break;
                case DurableTxnStateEnum::kAborted:
                    o(lg).txnState.transitionTo(
                        TransactionState::kAbortedWithPrepare,
                        TransactionState::TransitionValidation::kRelaxTransitionValidation);
                    break;
                // We should never be refreshing a prepared or in-progress transaction from
                // storage since it should already be in a valid state after replication
                // recovery.
                case DurableTxnStateEnum::kPrepared:
                case DurableTxnStateEnum::kInProgress:
                    MONGO_UNREACHABLE;
            }
        }
    }

    if (!_isInternalSession()) {
        const auto txnNumber = fetchHighestTxnNumberWithInternalSessions(opCtx, _sessionId());
        if (txnNumber > o().activeTxnNumberAndRetryCounter.getTxnNumber()) {
            _setNewTxnNumberAndRetryCounter(opCtx, {txnNumber, kUninitializedTxnRetryCounter});
        }
    }

    {
        std::lock_guard<Client> lg(*opCtx->getClient());
        o(lg).isValid = true;
    }
}

void TransactionParticipant::Participant::_refreshActiveTransactionParticipantsFromStorageIfNeeded(
    OperationContext* opCtx, bool fetchOplogEntries) {
    invariant(!opCtx->getClient()->isInDirectClient());
    invariant(!shard_role_details::getLocker(opCtx)->isLocked());

    auto parentTxnParticipant = _isInternalSessionForRetryableWrite()
        ? TransactionParticipant::get(opCtx, _session()->getParentSession())
        : *this;
    parentTxnParticipant._refreshSelfFromStorageIfNeeded(opCtx, fetchOplogEntries);

    auto& retryableWriteTxnParticipantCatalog =
        getRetryableWriteTransactionParticipantCatalog(opCtx);

    if (retryableWriteTxnParticipantCatalog.isValid()) {
        return;
    }

    // Populate the catalog if the session is running a retryable write, and reset it otherwise.
    if (const auto activeRetryableWriteTxnNumber =
            parentTxnParticipant._activeRetryableWriteTxnNumber()) {
        // Add parent Participant.
        retryableWriteTxnParticipantCatalog.addParticipant(parentTxnParticipant);

        // Add child participants.
        std::vector<TransactionParticipant::Participant> childTxnParticipants;

        // Make sure that every child session has a corresponding
        // Session/TransactionParticipant.
        try {
            performReadWithNoTimestampDBDirectClient(opCtx, [&](DBDirectClient* client) {
                FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
                findRequest.setFilter(
                    BSON(SessionTxnRecord::kParentSessionIdFieldName
                         << parentTxnParticipant._sessionId().toBSON()
                         << (std::string{SessionTxnRecord::kSessionIdFieldName} + "." +
                             std::string{LogicalSessionId::kTxnNumberFieldName})
                         << BSON("$gte" << *activeRetryableWriteTxnNumber)));
                findRequest.setProjection(BSON(SessionTxnRecord::kSessionIdFieldName << 1));
                findRequest.setHint(
                    BSON("$hint" << MongoDSessionCatalog::kConfigTxnsPartialIndexName));

                auto cursor = client->find(findRequest);

                while (cursor->more()) {
                    const auto doc = cursor->next();
                    const auto childLsid = LogicalSessionId::parse(
                        doc.getObjectField("_id"), IDLParserContext("LogicalSessionId"));
                    uassert(6202001,
                            str::stream()
                                << "Refresh expected the highest transaction number in the session "
                                << parentTxnParticipant._sessionId() << " to be "
                                << *activeRetryableWriteTxnNumber << " found a "
                                << NamespaceString::kSessionTransactionsTableNamespace
                                       .toStringForErrorMsg()
                                << " entry for an internal transaction for retryable writes with "
                                << "transaction number " << *childLsid.getTxnNumber(),
                            *childLsid.getTxnNumber() == *activeRetryableWriteTxnNumber);
                    auto sessionCatalog = SessionCatalog::get(opCtx);
                    sessionCatalog->scanSession(
                        childLsid,
                        [&](const ObservableSession& osession) {
                            auto childTxnParticipant =
                                TransactionParticipant::get(opCtx, osession.get());
                            childTxnParticipants.push_back(childTxnParticipant);
                        },
                        SessionCatalog::ScanSessionCreateSession::kYes);
                }
            });
        } catch (const ExceptionFor<ErrorCodes::BadValue>& ex) {
            rethrowPartialIndexQueryBadValueWithContext(ex);
            throw;
        }

        for (auto& childTxnParticipant : childTxnParticipants) {
            childTxnParticipant._refreshSelfFromStorageIfNeeded(opCtx, fetchOplogEntries);
            retryableWriteTxnParticipantCatalog.addParticipant(childTxnParticipant);
        }
    } else {
        retryableWriteTxnParticipantCatalog.reset();
    }

    retryableWriteTxnParticipantCatalog.markAsValid();
}

void TransactionParticipant::Participant::onWriteOpCompletedOnPrimary(
    OperationContext* opCtx,
    std::vector<StmtId> stmtIdsWritten,
    const SessionTxnRecord& sessionTxnRecord) {
    invariant(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
    invariant(sessionTxnRecord.getSessionId() == _sessionId());
    invariant(sessionTxnRecord.getTxnNum() == o().activeTxnNumberAndRetryCounter.getTxnNumber());

    if (o().txnState.isCommitted()) {
        // Only write statements in retryable internal transaction can bypass the checks in
        // beginOrContinue and get to here.
        invariant(_isInternalSessionForRetryableWrite());
        uasserted(5875603,
                  "Cannot perform writes in a retryable internal transaction that has already "
                  "committed");
    }

    // Sanity check that we don't double-execute statements
    for (const auto stmtId : stmtIdsWritten) {
        const auto stmtInfo = _checkStatementExecutedSelf(stmtId);
        if (stmtInfo) {
            fassertOnRepeatedExecution(_sessionId(),
                                       sessionTxnRecord.getTxnNum(),
                                       stmtId,
                                       stmtInfo->oplogEntryOpTime,
                                       sessionTxnRecord.getLastWriteOpTime());
        }
    }

    repl::UnreplicatedWritesBlock doNotReplicateWrites(opCtx);

    updateSessionEntry(opCtx, sessionTxnRecord);
    _registerUpdateCacheOnCommit(opCtx,
                                 std::move(stmtIdsWritten),
                                 sessionTxnRecord.getLastWriteOpTime(),
                                 sessionTxnRecord.getLastWriteDate());
}

void TransactionParticipant::Participant::addToAffectedNamespaces(OperationContext* opCtx,
                                                                  const NamespaceString& nss) {
    std::lock_guard<Client> lk(*opCtx->getClient());
    o(lk).affectedNamespaces.emplace(nss);
}

void TransactionParticipant::Participant::setPreparedSizeMetadata(
    boost::optional<std::vector<MultiOpSizeMetadata>> metadata) {
    p().preparedSizeMetadata = std::move(metadata);
}

void TransactionParticipant::Participant::setEndOfTransactionScopes(
    boost::optional<EndOfTransactionScopesInfo> scopes) {
    p().endOfTransactionScopes = std::move(scopes);
}

void TransactionParticipant::Participant::onRetryableWriteCloningCompleted(
    OperationContext* opCtx,
    std::vector<StmtId> stmtIdsWritten,
    const SessionTxnRecord& sessionTxnRecord) {
    invariant(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
    invariant(sessionTxnRecord.getSessionId() == _sessionId());
    invariant(sessionTxnRecord.getTxnNum() == o().activeTxnNumberAndRetryCounter.getTxnNumber());

    repl::UnreplicatedWritesBlock doNotReplicateWrites(opCtx);

    updateSessionEntry(opCtx, sessionTxnRecord);
    _registerUpdateCacheOnCommit(opCtx,
                                 std::move(stmtIdsWritten),
                                 sessionTxnRecord.getLastWriteOpTime(),
                                 sessionTxnRecord.getLastWriteDate());
}

void TransactionParticipant::Participant::_invalidate(WithLock wl) {
    o(wl).isValid = false;
    o(wl).activeTxnNumberAndRetryCounter = {kUninitializedTxnNumber, kUninitializedTxnRetryCounter};
    o(wl).lastWriteOpTime = repl::OpTime();
    o(wl).transactionRuntimeContext = boost::none;

    // Reset the transactions metrics.
    o(wl).transactionMetricsObserver.resetSingleTransactionStats(
        o().activeTxnNumberAndRetryCounter);
}

void TransactionParticipant::Participant::_resetRetryableWriteState(WithLock wl) {
    p().activeTxnCommittedStatements.reset();
    o(wl).hasIncompleteHistory = false;
    p().recoveredFromPreciseCheckpointRequiresOplogScan = false;
}

void TransactionParticipant::Participant::_resetTransactionStateAndUnlock(
    std::unique_lock<Client>* lk, OperationContext* opCtx, TransactionState::StateFlag state) {
    invariant(lk);
    invariant(lk->owns_lock());

    // If we are transitioning to kNone, we are either starting a new transaction or aborting a
    // prepared transaction for rollback. In the latter case, we will need to relax the
    // invariant that prevents transitioning from kPrepared to kNone.
    if (o().txnState.isPrepared() && state == TransactionState::kNone) {
        o(*lk).txnState.transitionTo(
            state, TransactionState::TransitionValidation::kRelaxTransitionValidation);
    } else {
        o(*lk).txnState.transitionTo(state);
    }

    p().transactionOperations.reset();
    p().preparedSizeMetadata = boost::none;
    p().endOfTransactionScopes = boost::none;
    o(*lk).affectedNamespaces.clear();
    o(*lk).prepareOpTime = repl::OpTime();
    o(*lk).recoveryPrepareOpTime = repl::OpTime();
    o(*lk).commitTimestamp = Timestamp();
    o(*lk).transactionRuntimeContext = boost::none;
    p().autoCommit = boost::none;
    p().needToWriteAbortEntry = false;

    // Swap out txnResourceStash while holding the Client lock, then release any locks held by this
    // participant and abort the storage transaction after releasing the lock. The transaction
    // rollback can block indefinitely if the storage engine recruits it for eviction. In that case
    // we should not be holding the Client lock, as that would block tasks like the periodic
    // transaction killer from making progress.
    using std::swap;
    boost::optional<TxnResources> temporary;
    swap(o(*lk).txnResourceStash, temporary);
    lk->unlock();

    // Make sure we have a valid OperationContext set in the RecoveryUnit when it is destroyed as it
    // is passed to registered rollback handlers.
    if (temporary && temporary->recoveryUnit()) {
        temporary->recoveryUnit()->setOperationContext(opCtx);
    }
    temporary = boost::none;
}

void TransactionParticipant::Participant::invalidate(OperationContext* opCtx) {
    std::unique_lock<Client> lk(*opCtx->getClient());

    uassert(ErrorCodes::PreparedTransactionInProgress,
            "Cannot invalidate prepared transaction",
            !o().txnState.isInSet(TransactionState::kPrepared));

    // Invalidate the session and clear both the retryable writes and transactional states on
    // this participant.
    _invalidate(lk);

    _resetRetryableWriteState(lk);
    // Get the RetryableWriteTransactionParticipantCatalog without checking the opCtx has checked
    // out this session since by design it is illegal to invalidate sessions with an opCtx that has
    // a session checked out.
    auto& retryableWriteTxnParticipantCatalog =
        getRetryableWriteTransactionParticipantCatalog(_session());
    if (!_isInternalSessionForNonRetryableWrite()) {
        // Don't invalidate the RetryableWriteTransactionParticipantCatalog upon invalidating an
        // internal transaction for a non-retryable write since the transaction is unrelated to
        // the retryable write or transaction in the original session that the write runs in.
        retryableWriteTxnParticipantCatalog.invalidate();
    }

    _resetTransactionStateAndUnlock(&lk, opCtx, TransactionState::kNone);
}

boost::optional<repl::OplogEntry>
TransactionParticipant::Participant::checkStatementExecutedAndFetchOplogEntry(
    OperationContext* opCtx, StmtId stmtId) const {
    const auto stmtInfo = _checkStatementExecuted(opCtx, stmtId);

    if (!stmtInfo) {
        return boost::none;
    }

    // Use a SideTransactionBlock since it is illegal to scan the oplog while in a write unit of
    // work.
    TransactionParticipant::SideTransactionBlock sideTxn(opCtx);

    // Before opening the storage snapshot (and before scanning the oplog), wait for all
    // earlier oplog writes to be visible. This is necessary because the transaction history
    // iterator will not be able to abandon the storage snapshot and wait.
    auto storageInterface = repl::StorageInterface::get(opCtx);
    storageInterface->waitForAllEarlierOplogWritesToBeVisible(opCtx);

    TransactionHistoryIterator txnIter(stmtInfo->oplogEntryOpTime);
    while (txnIter.hasNext()) {
        auto entry = txnIter.next(opCtx);

        if (entry.getCommandType() == repl::OplogEntry::CommandType::kApplyOps) {
            validateTransactionHistoryApplyOpsOplogEntry(entry);

            std::vector<repl::OplogEntry> innerEntries;
            repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &innerEntries);
            for (auto& innerEntry : innerEntries) {
                const auto& stmtIds = innerEntry.getStatementIds();
                if (std::find(stmtIds.begin(), stmtIds.end(), stmtId) != stmtIds.end()) {
                    if (auto commitTimestamp = stmtInfo->commitTimestamp) {
                        innerEntry.setCommitTransactionTimestamp(commitTimestamp);
                    }
                    return innerEntry;
                }
            }
        } else {
            const auto& stmtIds = entry.getStatementIds();
            invariant(!stmtIds.empty());
            if (std::find(stmtIds.begin(), stmtIds.end(), stmtId) != stmtIds.end()) {
                if (auto commitTimestamp = stmtInfo->commitTimestamp) {
                    entry.setCommitTransactionTimestamp(commitTimestamp);
                }
                return entry;
            }
        }
    }

    MONGO_UNREACHABLE;
}

bool TransactionParticipant::Participant::checkStatementExecuted(OperationContext* opCtx,
                                                                 StmtId stmtId) const {
    return bool(_checkStatementExecuted(opCtx, stmtId));
}

boost::optional<repl::OpTime>
TransactionParticipant::Participant::checkStatementExecutedAndGetOpTime(OperationContext* opCtx,
                                                                        StmtId stmtId) const {
    const auto stmtInfo = _checkStatementExecuted(opCtx, stmtId);
    if (!stmtInfo) {
        return boost::none;
    }
    return stmtInfo->oplogEntryOpTime;
}

boost::optional<Date_t>
TransactionParticipant::Participant::checkStatementExecutedAndGetWallClockTime(
    OperationContext* opCtx, StmtId stmtId) const {
    const auto stmtInfo = _checkStatementExecuted(opCtx, stmtId);
    if (!stmtInfo) {
        return boost::none;
    }
    return stmtInfo->wallClockTime;
}

boost::optional<TransactionParticipant::Participant::StatementInfo>
TransactionParticipant::Participant::_checkStatementExecuted(OperationContext* opCtx,
                                                             StmtId stmtId) const {
    const auto& retryableWriteTxnParticipantCatalog =
        getRetryableWriteTransactionParticipantCatalog(opCtx);
    invariant(retryableWriteTxnParticipantCatalog.isValid());
    invariant(retryableWriteTxnParticipantCatalog.getActiveTxnNumber() ==
              _activeRetryableWriteTxnNumber());

    if (auto stmtInfo = _checkStatementExecutedSelf(stmtId)) {
        return stmtInfo;
    }

    for (const auto& [sessionId, txnParticipant] :
         retryableWriteTxnParticipantCatalog.getParticipants()) {
        if (_sessionId() == sessionId || txnParticipant.transactionIsAborted()) {
            continue;
        }
        if (auto stmtInfo = txnParticipant._checkStatementExecutedSelf(stmtId)) {
            return stmtInfo;
        }
    }
    return boost::none;
}

boost::optional<Timestamp> TransactionParticipant::Participant::_getCommitTimestamp() const {
    if (transactionIsCommitted()) {
        tassert(11730802,
                "Expected a committed transaction to have a commit timestamp",
                !o().commitTimestamp.isNull());
        return o().commitTimestamp;
    }
    return boost::none;
}

boost::optional<TransactionParticipant::Participant::StatementInfo>
TransactionParticipant::Participant::_checkStatementExecutedSelf(StmtId stmtId) const {
    invariant(o().isValid);
    tassert(11373100,
            "Prepared transactions recovered from a precise checkpoint should not have "
            "activeTxnCommittedStatements",
            !p().recoveredFromPreciseCheckpointRequiresOplogScan);

    if (_isInternalSessionForRetryableWrite()) {
        invariant(!transactionIsAborted());
    }

    const auto& committedStatements = p().activeTxnCommittedStatements.getExpectAvailable();
    const auto it = committedStatements.find(stmtId);
    if (it == committedStatements.end()) {
        uassert(ErrorCodes::IncompleteTransactionHistory,
                str::stream() << "Incomplete history detected for transaction "
                              << o().activeTxnNumberAndRetryCounter.getTxnNumber() << " on session "
                              << _sessionId(),
                !o().hasIncompleteHistory);

        return boost::none;
    }

    const auto& tsPair = it->second;
    StatementInfo statementInfo(tsPair.first, tsPair.second);
    statementInfo.commitTimestamp = _getCommitTimestamp();
    return statementInfo;
}

namespace {
template <typename Name, typename Value>
requires(!std::is_unsigned_v<Value>)
void mapLogv2ToBSON(BSONObjBuilder& builder, const Name& name, const Value& value) {
    builder.append(name, value);
}

template <typename Name, typename Period>
void mapLogv2ToBSON(BSONObjBuilder& builder, const Name& name, const Duration<Period>& duration) {
    builder.append(fmt::format("{}{}", name, Duration<Period>::mongoUnitSuffix()),
                   duration.count());
}

template <typename Name>
void mapLogv2ToBSON(BSONObjBuilder& builder, const Name& name, const bool value) {
    builder.append(name, value);
}

template <typename Name, typename Integer>
requires std::is_unsigned_v<Integer>
void mapLogv2ToBSON(BSONObjBuilder& builder, const Name& name, std::add_const_t<Integer> integer) {
    builder.append(name, static_cast<std::make_signed_t<Integer>>(integer));
}

template <typename Name>
void mapLogv2ToBSON(BSONObjBuilder& builder,
                    const Name& name,
                    const logv2::CustomAttributeValue& value) {
    if (value.BSONSerialize) {
        BSONObjBuilder sub = builder.subobjStart(name);
        value.BSONSerialize(sub);
        sub.done();
    } else if (value.toBSONArray) {
        builder.append(name, value.toBSONArray());
    } else if (value.BSONAppend) {
        value.BSONAppend(builder, name);
    } else if (value.stringSerialize) {
        fmt::memory_buffer out;
        value.stringSerialize(out);
        builder.append(name, std::string_view{out.data(), out.size()});
    } else if (value.toString) {
        builder.append(name, value.toString());
    } else {
        // NOTE: hitting this failure indicates we did not correctly handle all cases produced by
        // construction logic in `attribute_storage.h` that construct CustomAttributeValue instances
        MONGO_UNREACHABLE;
    }
}
}  // namespace

BSONObj TransactionParticipant::Participant::getTransactionInfoForLogForTest(
    OperationContext* opCtx,
    const SingleThreadedLockStats* lockStats,
    bool committed,
    const APIParameters& apiParameters,
    const repl::ReadConcernArgs& readConcernArgs) const {

    TerminationCause terminationCause =
        committed ? TerminationCause::kCommitted : TerminationCause::kAborted;
    logv2::DynamicAttributes attrs;
    _transactionInfoForLog(
        opCtx, lockStats, terminationCause, apiParameters, readConcernArgs, attrs);
    BSONObjBuilder builder;
    logv2::TypeErasedAttributeStorage(attrs).apply(
        [&](const auto& name, const auto& value) { mapLogv2ToBSON(builder, name, value); });
    return builder.obj();
}


void TransactionParticipant::Participant::addCommittedStmtIds(
    OperationContext* opCtx,
    const std::vector<StmtId>& stmtIdsCommitted,
    const repl::OpTime& writeOpTime,
    Date_t writeWallClockTime) {
    std::lock_guard<Client> lg(*opCtx->getClient());
    for (auto stmtId : stmtIdsCommitted) {
        p().activeTxnCommittedStatements.getExpectAvailable().emplace(
            stmtId, std::pair(writeOpTime, writeWallClockTime));
    }
}

void TransactionParticipant::Participant::handleWouldChangeOwningShardError(
    OperationContext* opCtx,
    std::shared_ptr<const WouldChangeOwningShardInfo> wouldChangeOwningShardInfo) {
    if (o().txnState.isNone() && p().autoCommit == boost::none) {
        // If this was a retryable write, reset the transaction state so this participant can be
        // reused for the transaction mongos will use to handle the WouldChangeOwningShard error.

        if (opCtx->getClient()->isInDirectClient()) {
            return;
        }

        invariant(opCtx->getTxnNumber());
        std::lock_guard<Client> lk(*opCtx->getClient());
        _resetRetryableWriteState(lk);
    } else if (_isInternalSessionForRetryableWrite() &&
               // (Ignore FCV check): The feature flag is fully disabled.
               feature_flags::gFeatureFlagUpdateDocumentShardKeyUsingTransactionApi
                   .isEnabledAndIgnoreFCVUnsafe()) {
        // If this was a retryable transaction, add a sentinel noop to the transaction's operations
        // so retries can detect that a WouldChangeOwningShard error was thrown and know to throw
        // IncompleteTransactionHistory.

        uassert(5918601,
                "Expected retryable internal session to have a transaction, not a retryable write",
                p().autoCommit != boost::none);
        repl::ReplOperation operation;
        operation.setOpType(repl::OpTypeEnum::kNoop);
        operation.setObject(kWouldChangeOwningShardSentinel);
        // Set the "o2" field to differentiate between a WouldChangeOwningShard noop oplog entry
        // written while handling a WouldChangeOwningShard error and a noop oplog entry with
        // {"o": {$wouldChangeOwningShard: 1}} written by an external client through the
        // appendOplogNote command.
        operation.setObject2(BSONObj());

        // Required by chunk migration and resharding.
        invariant(wouldChangeOwningShardInfo->getNs());
        invariant(wouldChangeOwningShardInfo->getUuid());
        operation.setNss(*wouldChangeOwningShardInfo->getNs());
        operation.setUuid(*wouldChangeOwningShardInfo->getUuid());
        if (wouldChangeOwningShardInfo->getPreImageReshardingDestinedShard()) {
            operation.setDestinedRecipient(
                wouldChangeOwningShardInfo->getPreImageReshardingDestinedShard());
        }
        // Required by chunk migration.
        invariant(wouldChangeOwningShardInfo->getNs());
        operation.setNss(*wouldChangeOwningShardInfo->getNs());

        // The operation that triggers WouldChangeOwningShard should always be the first in its
        // transaction.
        operation.setInitializedStatementIds({0});

        addTransactionOperation(opCtx, operation);
    }
}

void TransactionParticipant::Participant::addPreparedTransactionPreciseCheckpointRecoveryFields(
    SessionTxnRecord& sessionTxnRecord) const {
    MongoDSessionCatalog::addCanonicalizedNamespacesToTxnEntry(affectedNamespaces(),
                                                               sessionTxnRecord);
}

void TransactionParticipant::Participant::_registerUpdateCacheOnCommit(
    OperationContext* opCtx,
    std::vector<StmtId> stmtIdsWritten,
    const repl::OpTime& lastStmtIdWriteOpTime,
    Date_t wallClockTime) {
    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
        [stmtIdsWritten = std::move(stmtIdsWritten), lastStmtIdWriteOpTime, wallClockTime](
            OperationContext* opCtx, boost::optional<Timestamp>) {
            TransactionParticipant::Participant participant(opCtx);
            invariant(participant.o().isValid);

            RetryableWritesStats::get(opCtx->getServiceContext())
                ->incrementTransactionsCollectionWriteCount();

            std::lock_guard<Client> lg(*opCtx->getClient());

            // The cache of the last written record must always be advanced after a write so that
            // subsequent writes have the correct point to start from.
            participant.o(lg).lastWriteOpTime = lastStmtIdWriteOpTime;

            const auto& writeWallClockTime = wallClockTime;
            for (const auto stmtId : stmtIdsWritten) {
                if (stmtId == kIncompleteHistoryStmtId) {
                    participant.o(lg).hasIncompleteHistory = true;
                    continue;
                }

                const auto insertRes =
                    participant.p().activeTxnCommittedStatements.getExpectAvailable().emplace(
                        stmtId, std::pair(lastStmtIdWriteOpTime, writeWallClockTime));
                if (!insertRes.second) {
                    const auto& existingOpTime = insertRes.first->second.first;
                    fassertOnRepeatedExecution(participant._sessionId(),
                                               participant.o().activeTxnNumberAndRetryCounter,
                                               stmtId,
                                               existingOpTime,
                                               lastStmtIdWriteOpTime);
                }
            }

            // If this is the first time executing a retryable write, we should indicate that to
            // the transaction participant.
            if (participant.o(lg).txnState.isNone()) {
                participant.o(lg).txnState.transitionTo(TransactionState::kExecutedRetryableWrite);
            }
        });

    onPrimaryTransactionalWrite.execute([&](const BSONObj& data) {
        const auto closeConnectionElem = data["closeConnection"];
        if (closeConnectionElem.eoo() || closeConnectionElem.Bool()) {
            if (auto session = opCtx->getClient()->session()) {
                session->end();
            }
        }

        const auto failBeforeCommitExceptionElem = data["failBeforeCommitExceptionCode"];
        if (!failBeforeCommitExceptionElem.eoo()) {
            const auto failureCode = ErrorCodes::Error(int(failBeforeCommitExceptionElem.Number()));
            uasserted(failureCode,
                      str::stream() << "Failing write for " << _sessionId() << ":"
                                    << o().activeTxnNumberAndRetryCounter.getTxnNumber()
                                    << " due to failpoint. The write must not be reflected.");
        }
    });
}

std::size_t getMaxNumberOfTransactionOperationsInSingleOplogEntry() {
    tassert(6278503,
            "gMaxNumberOfTransactionOperationsInSingleOplogEntry should be positive number",
            gMaxNumberOfTransactionOperationsInSingleOplogEntry > 0);
    return static_cast<std::size_t>(gMaxNumberOfTransactionOperationsInSingleOplogEntry);
}

std::size_t getMaxSizeOfTransactionOperationsInSingleOplogEntryBytes() {
    return static_cast<std::size_t>(BSONObjMaxUserSize);
}

}  // namespace mongo
