// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_catalog_mongod_transaction_interface_impl.h"

#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/logv2/log.h"
#include "mongo/s/transaction_router.h"
#include "mongo/util/assert_util.h"

#include <cstdint>
#include <utility>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTransaction

namespace mongo {

bool MongoDSessionCatalogTransactionInterfaceImpl::isTransactionPrepared(
    const ObservableSession& session) {
    const auto participant = TransactionParticipant::get(session);
    return participant.transactionIsPrepared();
}

bool MongoDSessionCatalogTransactionInterfaceImpl::isTransactionInProgress(
    OperationContext* opCtx) {
    const auto txnParticipant = TransactionParticipant::get(opCtx);
    return txnParticipant.transactionIsInProgress();
}

std::string MongoDSessionCatalogTransactionInterfaceImpl::transactionStateDescriptor(
    OperationContext* opCtx) {
    const auto participant = TransactionParticipant::get(opCtx);
    return participant.transactionStateDescriptor();
}

void MongoDSessionCatalogTransactionInterfaceImpl::refreshTransactionFromStorageIfNeeded(
    OperationContext* opCtx) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    txnParticipant.refreshFromStorageIfNeeded(opCtx);
}

void MongoDSessionCatalogTransactionInterfaceImpl::invalidateTransactionOnCheckInIfNeeded(
    OperationContext* opCtx) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    if (txnParticipant && txnParticipant.shouldInvalidateBeforeCheckIn()) {
        LOGV2_DEBUG(11374004,
                    2,
                    "Invalidating retryable internal transaction recovered from precise checkpoint "
                    "on check-in to force oplog scan on next access",
                    "lsid"_attr = opCtx->getLogicalSessionId(),
                    "txnNumber"_attr = opCtx->getTxnNumber());
        txnParticipant.invalidate(opCtx);
    }
}

void MongoDSessionCatalogTransactionInterfaceImpl::onSessionYield(OperationContext* opCtx) {
    if (auto txnParticipant = TransactionParticipant::get(opCtx)) {
        txnParticipant.registerSessionYield(opCtx);
    }
}

void MongoDSessionCatalogTransactionInterfaceImpl::onSessionUnyield(OperationContext* opCtx) {
    TransactionParticipant::releaseSessionYield(opCtx);
}

void MongoDSessionCatalogTransactionInterfaceImpl::
    refreshTransactionFromStorageIfNeededNoOplogEntryFetch(OperationContext* opCtx) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    txnParticipant.refreshFromStorageIfNeededNoOplogEntryFetch(opCtx);
}

void MongoDSessionCatalogTransactionInterfaceImpl::beginOrContinueTransactionUnconditionally(
    OperationContext* opCtx, TxnNumberAndRetryCounter txnNumberAndRetryCounter) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    txnParticipant.beginOrContinueTransactionUnconditionally(
        opCtx, std::move(txnNumberAndRetryCounter), boost::none);
}

void MongoDSessionCatalogTransactionInterfaceImpl::abortTransaction(
    OperationContext* opCtx, const SessionTxnRecord& txnRecord) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    LOGV2_DEBUG(21978,
                3,
                "Aborting transaction",
                "sessionId"_attr = txnRecord.getSessionId().toBSON(),
                "txnNumber"_attr = txnRecord.getTxnNum());
    txnParticipant.abortTransaction(opCtx);
    opCtx->resetMultiDocumentTransactionState();
}

void MongoDSessionCatalogTransactionInterfaceImpl::refreshLocksForPreparedTransaction(
    OperationContext* opCtx, const OperationSessionInfo& sessionInfo) {
    auto txnParticipant = TransactionParticipant::get(opCtx);
    LOGV2_DEBUG(21979,
                3,
                "Restoring locks of prepared transaction",
                "sessionId"_attr = sessionInfo.getSessionId()->getId(),
                "txnNumberAndRetryCounter"_attr =
                    txnParticipant.getActiveTxnNumberAndRetryCounter());
    txnParticipant.refreshLocksForPreparedTransaction(opCtx, /*yieldLocks=*/false);
}

void MongoDSessionCatalogTransactionInterfaceImpl::invalidateSessionToKill(
    OperationContext* opCtx, const SessionToKill& session) {
    auto participant = TransactionParticipant::get(session);
    participant.invalidate(opCtx);
}

MongoDSessionCatalogTransactionInterface::ScanSessionsCallbackFn
MongoDSessionCatalogTransactionInterfaceImpl::makeParentSessionWorkerFnForReap(
    TxnNumber* parentSessionActiveTxnNumber) {
    return [parentSessionActiveTxnNumber](ObservableSession& parentSession) {
        const auto& transactionSessionId = parentSession.getSessionId();
        const auto txnParticipant = TransactionParticipant::get(parentSession);
        const auto txnRouter = TransactionRouter::get(parentSession);

        *parentSessionActiveTxnNumber =
            txnParticipant.getActiveTxnNumberAndRetryCounter().getTxnNumber();
        if (txnParticipant.canBeReaped() && txnRouter.canBeReaped()) {
            LOGV2_DEBUG(6753702,
                        5,
                        "Marking parent transaction session for reap",
                        "lsid"_attr = transactionSessionId);
            // This is an external session so it can be reaped if and only if all of its
            // internal sessions can be reaped.
            parentSession.markForReap(ObservableSession::ReapMode::kNonExclusive);
        }
    };
}

MongoDSessionCatalogTransactionInterface::ScanSessionsCallbackFn
MongoDSessionCatalogTransactionInterfaceImpl::makeChildSessionWorkerFnForReap(
    const TxnNumber& parentSessionActiveTxnNumber) {
    return [&parentSessionActiveTxnNumber](ObservableSession& childSession) {
        const auto& transactionSessionId = childSession.getSessionId();
        const auto txnParticipant = TransactionParticipant::get(childSession);
        const auto txnRouter = TransactionRouter::get(childSession);

        if (txnParticipant.canBeReaped() && txnRouter.canBeReaped()) {
            if (isInternalSessionForNonRetryableWrite(transactionSessionId)) {
                LOGV2_DEBUG(6753703,
                            5,
                            "Marking child transaction session for reap",
                            "lsid"_attr = transactionSessionId);
                // This is an internal session for a non-retryable write so it can be reaped
                // independently of the external session that write ran in.
                childSession.markForReap(ObservableSession::ReapMode::kExclusive);
            } else if (isInternalSessionForRetryableWrite(transactionSessionId)) {
                LOGV2_DEBUG(6753704,
                            5,
                            "Marking child transaction session for reap",
                            "lsid"_attr = transactionSessionId);
                // This is an internal session for a retryable write so it must be reaped
                // atomically with the external session and internal sessions for that
                // retryable write, unless the write is no longer active (i.e. there is
                // already a retryable write or transaction with a higher txnNumber).
                childSession.markForReap(*transactionSessionId.getTxnNumber() <
                                                 parentSessionActiveTxnNumber
                                             ? ObservableSession::ReapMode::kExclusive
                                             : ObservableSession::ReapMode::kNonExclusive);
            } else {
                MONGO_UNREACHABLE;
            }
        }
    };
}

MongoDSessionCatalogTransactionInterface::KillSessionsPredicateFn
MongoDSessionCatalogTransactionInterfaceImpl::makeKillPredicateForStepUp() {
    return [](const ObservableSession& session) {
        const auto txnParticipant = TransactionParticipant::get(session);
        return !txnParticipant.transactionIsOpen();
    };
}

MongoDSessionCatalogTransactionInterface::ScanSessionsReadOnlyCallbackFn
MongoDSessionCatalogTransactionInterfaceImpl::makeScanFnForStepUp(
    std::vector<OperationSessionInfo>* sessionsToReacquireLocks) {
    return [sessionsToReacquireLocks](const ObservableSession& session) {
        const auto txnParticipant = TransactionParticipant::get(session);
        if (txnParticipant.transactionIsPrepared()) {
            const auto txnNumberAndRetryCounter =
                txnParticipant.getActiveTxnNumberAndRetryCounter();

            OperationSessionInfo sessionInfo;
            sessionInfo.setSessionId(session.getSessionId());
            sessionInfo.setTxnNumber(txnNumberAndRetryCounter.getTxnNumber());
            sessionInfo.setTxnRetryCounter(txnNumberAndRetryCounter.getTxnRetryCounter());
            sessionsToReacquireLocks->emplace_back(sessionInfo);
        }
    };
}

MongoDSessionCatalogTransactionInterface::ScanSessionsCallbackFn
MongoDSessionCatalogTransactionInterfaceImpl::makeSessionWorkerFnForEagerReap(
    TxnNumber clientTxnNumberStarted, SessionCatalog::Provenance provenance) {
    return [clientTxnNumberStarted, provenance](ObservableSession& osession) {
        const auto& transactionSessionId = osession.getSessionId();
        const auto txnParticipant = TransactionParticipant::get(osession);
        const auto txnRouter = TransactionRouter::get(osession);

        // If a retryable session has been used for a TransactionParticipant, it may be in the
        // retryable participant catalog. A participant triggers eager reaping after clearing its
        // participant catalog, but a router may trigger reaping before, so we can only eager reap
        // an initialized participant if the reap came from the participant role.
        if (provenance == SessionCatalog::Provenance::kParticipant ||
            txnParticipant.getActiveTxnNumberAndRetryCounter().getTxnNumber() ==
                kUninitializedTxnNumber) {
            // A participant that has yielded its session is still referenced by the operation that
            // yielded it, even though it may have no open transaction, so it must not be reaped.
            if (isInternalSessionForRetryableWrite(transactionSessionId) &&
                *transactionSessionId.getTxnNumber() < clientTxnNumberStarted &&
                txnRouter.canBeReaped() && txnParticipant.canBeReaped()) {
                osession.markForReap(ObservableSession::ReapMode::kExclusive);
            }
        }
    };
}
}  // namespace mongo
