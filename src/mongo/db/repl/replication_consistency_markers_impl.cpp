// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/replication_consistency_markers_impl.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/rss/persistence_provider.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/lock_manager/locker.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_role.h"  // for acquireCollection() and CollectionAcquisitionRequest
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/control/journal_flusher.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"

#include <array>
#include <mutex>
#include <string>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication


namespace mongo {
namespace repl {


namespace {
const BSONObj kInitialSyncFlag(BSON(MinValidDocument::kInitialSyncFlagFieldName << true));
const BSONObj kOplogTruncateAfterPointId(BSON("_id" << "oplogTruncateAfterPoint"));
}  // namespace

ReplicationConsistencyMarkersImpl::ReplicationConsistencyMarkersImpl(
    StorageInterface* storageInterface)
    : ReplicationConsistencyMarkersImpl(storageInterface,
                                        NamespaceString::kDefaultMinValidNamespace,
                                        NamespaceString::kDefaultOplogTruncateAfterPointNamespace,
                                        NamespaceString::kDefaultInitialSyncIdNamespace,
                                        NamespaceString::kDefaultRecordIdsGroupIdNamespace) {}

ReplicationConsistencyMarkersImpl::ReplicationConsistencyMarkersImpl(
    StorageInterface* storageInterface,
    NamespaceString minValidNss,
    NamespaceString oplogTruncateAfterPointNss,
    NamespaceString initialSyncIdNss,
    NamespaceString recordIdsGroupIdNss)
    : _storageInterface(storageInterface),
      _minValidNss(minValidNss),
      _oplogTruncateAfterPointNss(oplogTruncateAfterPointNss),
      _initialSyncIdNss(initialSyncIdNss),
      _recordIdsGroupIdNss(recordIdsGroupIdNss) {}

boost::optional<MinValidDocument> ReplicationConsistencyMarkersImpl::_getMinValidDocument(
    OperationContext* opCtx) const {
    auto result = _storageInterface->findSingleton(opCtx, _minValidNss);
    if (!result.isOK()) {
        if (result.getStatus() == ErrorCodes::NamespaceNotFound ||
            result.getStatus() == ErrorCodes::CollectionIsEmpty) {
            return boost::none;
        }
        // Fail if there is an error other than the collection being missing or being empty.
        fassertFailedWithStatus(40466, result.getStatus());
    }

    auto minValid = MinValidDocument::parse(result.getValue());
    return minValid;
}

void ReplicationConsistencyMarkersImpl::_updateMinValidDocument(OperationContext* opCtx,
                                                                const BSONObj& updateSpec) {
    // TODO SERVER-104334: Writes on minValid document should always be untimestamped even if the
    // collection is timestamped. We allow an untimestamped write in this instance so that WT
    // doesn't complain about timestamp violations if it encounters a timestamped entry during very
    // rapid upgrades.
    shard_role_details::getRecoveryUnit(opCtx)->allowOneUntimestampedWrite();
    Status status = _storageInterface->putSingleton(opCtx, _minValidNss, {updateSpec, Timestamp()});
    invariant(status);
}

void ReplicationConsistencyMarkersImpl::initializeMinValidDocument(OperationContext* opCtx) {
    LOGV2_DEBUG(21282, 3, "Initializing minValid document");

    // This initializes the values of the required fields if they are not already set.
    // If one of the fields is already set, the $max will prefer the existing value since it
    // will always be greater than the provided ones.
    // The initialization write should go into the first checkpoint taken, so we provide no
    // timestamp. The 'minValid' document could exist already and this could simply add fields to
    // the 'minValid' document, but we still want the initialization write to go into the next
    // checkpoint since a newly initialized 'minValid' document is always valid.
    BSONObj upsert = BSON("$max" << BSON(MinValidDocument::kMinValidTimestampFieldName
                                         << Timestamp() << MinValidDocument::kMinValidTermFieldName
                                         << OpTime::kUninitializedTerm));
    _updateMinValidDocument(opCtx, upsert);
}

bool ReplicationConsistencyMarkersImpl::getInitialSyncFlag(OperationContext* opCtx) const {
    auto doc = _getMinValidDocument(opCtx);
    if (!doc) {
        LOGV2_DEBUG(
            21283, 3, "No min valid document found, returning initial sync flag value of false");
        return false;
    }

    boost::optional<bool> flag = doc->getInitialSyncFlag();
    if (!flag) {
        LOGV2_DEBUG(
            21284, 3, "No initial sync flag set, returning initial sync flag value of false");
        return false;
    }

    LOGV2_DEBUG(21285, 3, "Returning initial sync flag value", "flag"_attr = flag.value());
    return flag.value();
}

void ReplicationConsistencyMarkersImpl::setInitialSyncFlag(OperationContext* opCtx) {
    LOGV2_DEBUG(21286, 3, "Setting initial sync flag");
    BSONObj update = BSON("$set" << kInitialSyncFlag);
    _updateMinValidDocument(opCtx, update);
    JournalFlusher::get(opCtx)->waitForJournalFlush();
}

void ReplicationConsistencyMarkersImpl::clearInitialSyncFlag(OperationContext* opCtx) {
    LOGV2_DEBUG(21287, 3, "Clearing initial sync flag");

    // At this point, we have already updated our initialDataTimestamp from
    // Timestamp::kAllowUnstableCheckpointsSentinel to lastAppliedTimestamp, we are no longer
    // allowed to take unstable checkpoints. So, this minValid update will only be covered by the
    // first stable checkpoint taken after initial sync (when the stable timestamp is >= the
    // initialDataTimestamp). If we crash before the first stable checkpoint is taken, we are
    // guaranteed to come back up with the initial sync flag. In this corner case, this node has to
    // be resynced.
    BSONObj update = BSON("$unset" << kInitialSyncFlag);

    _updateMinValidDocument(opCtx, update);

    // Make sure to clear the oplogTrucateAfterPoint in case it is stale. Otherwise, we risk the
    // possibility of deleting oplog entries that we want to keep. It is safe to clear this
    // here since we are consistent at the top of our oplog at this point.
    invariant(!isOplogTruncateAfterPointBeingUsedForPrimary(),
              "Clearing the truncate point while primary is unsafe: it is asynchronously updated.");
    setOplogTruncateAfterPoint(opCtx, Timestamp());

    if (!getGlobalServiceContext()->getStorageEngine()->isEphemeral()) {
        // This will set lastDurable after journal flush is completed so we after this function, we
        // will have both valid lastApplied and lastDurable.
        JournalFlusher::get(opCtx)->waitForJournalFlush();
    }
}

void ReplicationConsistencyMarkersImpl::setAppliedThrough(OperationContext* opCtx,
                                                          const OpTime& optime) {
    invariant(!optime.isNull());
    LOGV2_DEBUG(21291,
                3,
                "Setting appliedThrough",
                "appliedThroughString"_attr = optime.toString(),
                "appliedThroughBSON"_attr = optime.toBSON());

    // We set the 'appliedThrough' to the provided timestamp. The 'appliedThrough' is only valid
    // in checkpoints that contain all writes through this timestamp since it indicates the top of
    // the oplog.
    BSONObj update = BSON("$set" << BSON(MinValidDocument::kAppliedThroughFieldName << optime));
    _updateMinValidDocument(opCtx, update);
}

void ReplicationConsistencyMarkersImpl::clearAppliedThrough(OperationContext* opCtx) {
    LOGV2_DEBUG(21292, 3, "Clearing appliedThrough");
    BSONObj update = BSON("$unset" << BSON(MinValidDocument::kAppliedThroughFieldName << 1));
    _updateMinValidDocument(opCtx, update);
}

OpTime ReplicationConsistencyMarkersImpl::getAppliedThrough(OperationContext* opCtx) const {
    auto doc = _getMinValidDocument(opCtx);
    invariant(doc);  // Initialized at startup so it should never be missing.

    auto appliedThrough = doc->getAppliedThrough();
    if (!appliedThrough) {
        LOGV2_DEBUG(
            21293, 3, "No appliedThrough OpTime set, returning empty appliedThrough OpTime");
        return {};
    }
    LOGV2_DEBUG(21294,
                3,
                "Returning appliedThrough",
                "appliedThroughString"_attr = appliedThrough->toString(),
                "appliedThroughBSON"_attr = appliedThrough->toBSON());

    return appliedThrough.value();
}

void ReplicationConsistencyMarkersImpl::ensureFastCountOnOplogTruncateAfterPoint(
    OperationContext* opCtx) {
    LOGV2_DEBUG(
        21295,
        3,
        "Updating cached fast-count on oplog truncate after point collection in case an unclean "
        "shutdown caused it to become incorrect",
        "oplogTruncateAfterPointNamespace"_attr = _oplogTruncateAfterPointNss);

    auto result = _storageInterface->findSingleton(opCtx, _oplogTruncateAfterPointNss);

    if (result.getStatus() == ErrorCodes::NamespaceNotFound) {
        return;
    }

    if (result.getStatus() == ErrorCodes::CollectionIsEmpty) {
        // The count is updated before successful commit of a write, so unclean shutdown can leave
        // the value incorrectly set to one.
        invariant(_storageInterface->setCollectionCount(opCtx, _oplogTruncateAfterPointNss, 0));
        return;
    }

    if (result.getStatus() == ErrorCodes::TooManyMatchingDocuments) {
        fassert(51265,
                {result.getStatus().code(),
                 str::stream() << "More than one document was found in the '"
                               << NamespaceString::kDefaultOplogTruncateAfterPointNamespace
                                      .toStringForErrorMsg()
                               << "' collection. Users should not write to this collection. Please "
                                  "delete the excess documents"});
    }
    fassert(51266, result.getStatus());

    // We can safely set a count of one. We know that we only ever write one document, and the
    // success of findSingleton above confirms only one document exists in the collection.
    invariant(_storageInterface->setCollectionCount(opCtx, _oplogTruncateAfterPointNss, 1));
}

Status ReplicationConsistencyMarkersImpl::_upsertOplogTruncateAfterPointDocument(
    const CollectionPtr& collection, OperationContext* opCtx, const BSONObj& doc) {

    uassert(ErrorCodes::NamespaceNotFound,
            str::stream() << "Unable to persist transaction state because the session transaction "
                             "collection is missing. This indicates that the "
                          << _oplogTruncateAfterPointNss.toStringForErrorMsg()
                          << " collection has been manually deleted.",
            collection);
    return writeConflictRetry(
        opCtx, "upsertOplogTruncateAfterPointDocument", _oplogTruncateAfterPointNss, [&] {
            WriteUnitOfWork wuow(opCtx);

            if (!_oplogTruncateRecordId) {
                auto idIndex = collection->getIndexCatalog()->findIdIndex(opCtx);

                auto indexAccess = idIndex->accessMethod()->asSortedData();

                auto recordId = indexAccess->findSingle(opCtx,
                                                        *shard_role_details::getRecoveryUnit(opCtx),
                                                        collection,
                                                        idIndex,
                                                        kOplogTruncateAfterPointId);

                if (recordId.isNull()) {
                    // insert case.
                    auto status = collection_internal::insertDocument(opCtx,
                                                                      collection,
                                                                      InsertStatement(doc),
                                                                      /*opDebug=*/nullptr,
                                                                      /*fromMigrate=*/false);

                    if (!status.isOK()) {
                        return status;
                    }

                    wuow.commit();
                    return Status::OK();
                }

                _oplogTruncateRecordId = recordId;
            }

            // Update the record with the storage engine API to avoid op observers for this
            // non-replicated collection
            uassertStatusOK(collection->getRecordStore()->updateRecord(
                opCtx,
                *shard_role_details::getRecoveryUnit(opCtx),
                _oplogTruncateRecordId.get(),
                doc.objdata(),
                doc.objsize()));

            wuow.commit();

            return Status::OK();
        });
}


Status ReplicationConsistencyMarkersImpl::_setOplogTruncateAfterPoint(
    const CollectionPtr& collection, OperationContext* opCtx, const Timestamp& timestamp) {
    LOGV2_DEBUG(21296,
                3,
                "Setting oplog truncate after point",
                "oplogTruncateAfterPoint"_attr = timestamp.toBSON());

    return _upsertOplogTruncateAfterPointDocument(
        collection,
        opCtx,
        BSON("_id" << "oplogTruncateAfterPoint"
                   << OplogTruncateAfterPointDocument::kOplogTruncateAfterPointFieldName
                   << timestamp));
}

void ReplicationConsistencyMarkersImpl::setOplogTruncateAfterPoint(OperationContext* opCtx,
                                                                   const Timestamp& timestamp) {

    AutoGetCollection autoTruncateColl(opCtx, _oplogTruncateAfterPointNss, MODE_IX);

    fassert(40512, _setOplogTruncateAfterPoint(*autoTruncateColl, opCtx, timestamp));

    if (timestamp != Timestamp::min()) {
        // Update the oplog pin so we don't delete oplog history past the oplogTruncateAfterPoint.
        _storageInterface->setPinnedOplogTimestamp(opCtx, timestamp);
    } else {
        // Set Timestamp::max() to nullify the pin, rather than pinning all oplog history with a
        // Timestamp::min().
        _storageInterface->setPinnedOplogTimestamp(opCtx, Timestamp::max());
    }

    // If the oplogTruncateAfterPoint is manually reset via this function, then we need to clear the
    // cached last no-holes oplog entry. This is important so that
    // refreshOplogTruncateAfterPointIfPrimary always returns the latest oplog entry without
    // skipping it.
    std::lock_guard<std::mutex> lk(_refreshOplogTruncateAfterPointMutex);
    _lastNoHolesOplogTimestamp = boost::none;
    _lastNoHolesOplogOpTimeAndWallTime = boost::none;
}

boost::optional<OplogTruncateAfterPointDocument>
ReplicationConsistencyMarkersImpl::_getOplogTruncateAfterPointDocument(
    OperationContext* opCtx) const {
    auto doc = _storageInterface->findById(
        opCtx, _oplogTruncateAfterPointNss, kOplogTruncateAfterPointId["_id"]);

    if (!doc.isOK()) {
        if (doc.getStatus() == ErrorCodes::NoSuchKey ||
            doc.getStatus() == ErrorCodes::NamespaceNotFound) {
            return boost::none;
        } else {
            // Fails if there is an error other than the collection being missing or being empty.
            fassertFailedWithStatus(40510, doc.getStatus());
        }
    }

    auto oplogTruncateAfterPoint = OplogTruncateAfterPointDocument::parse(doc.getValue());
    return oplogTruncateAfterPoint;
}

Timestamp ReplicationConsistencyMarkersImpl::getOplogTruncateAfterPoint(
    OperationContext* opCtx) const {
    auto truncatePointDoc = _getOplogTruncateAfterPointDocument(opCtx);
    if (!truncatePointDoc) {
        LOGV2_DEBUG(
            21297, 3, "Returning empty oplog truncate after point since document did not exist");
        return Timestamp();
    }
    Timestamp truncatePointTimestamp = truncatePointDoc->getOplogTruncateAfterPoint();

    LOGV2_DEBUG(21298,
                3,
                "Returning oplog truncate after point",
                "oplogTruncateAfterPoint"_attr = truncatePointTimestamp);
    return truncatePointTimestamp;
}

void ReplicationConsistencyMarkersImpl::startUsingOplogTruncateAfterPointForPrimary() {
    std::lock_guard<std::mutex> lk(_truncatePointIsPrimaryMutex);
    // There is only one path to stepup and it is not called redundantly.
    invariant(!_isPrimary);
    _isPrimary = true;
}

void ReplicationConsistencyMarkersImpl::stopUsingOplogTruncateAfterPointForPrimary() {
    std::lock_guard<std::mutex> lk(_truncatePointIsPrimaryMutex);
    _isPrimary = false;
}

bool ReplicationConsistencyMarkersImpl::isOplogTruncateAfterPointBeingUsedForPrimary() const {
    std::lock_guard<std::mutex> lk(_truncatePointIsPrimaryMutex);
    return _isPrimary;
}

void ReplicationConsistencyMarkersImpl::setOplogTruncateAfterPointToTopOfOplog(
    OperationContext* opCtx) {
    auto timestamp = _storageInterface->getLatestOplogTimestamp(opCtx);
    LOGV2_DEBUG(21551,
                3,
                "Initializing oplog truncate after point",
                "oplogTruncateAfterPoint"_attr = timestamp);
    setOplogTruncateAfterPoint(opCtx, timestamp);
}

boost::optional<OpTimeAndWallTime>
ReplicationConsistencyMarkersImpl::refreshOplogTruncateAfterPointIfPrimary(
    OperationContext* opCtx) {

    if (!isOplogTruncateAfterPointBeingUsedForPrimary()) {
        // Stepdown clears the truncate point, after which the truncate point is set manually as
        // needed, so nothing should be done here -- else we might truncate something we should not.
        return boost::none;
    }

    // Temporarily allow writes if ignoreAndDisallowWrites is set on the recovery unit so the
    // truncate point can be updated. The ignoreAndDisallowWrites setting only allows reads.
    auto originalBehavior =
        shard_role_details::getRecoveryUnit(opCtx)->getPrepareConflictBehavior();
    if (originalBehavior == PrepareConflictBehavior::ignoreAndDisallowWrites) {
        shard_role_details::getRecoveryUnit(opCtx)->setPrepareConflictBehavior(
            PrepareConflictBehavior::ignoreAndAllowWrites);
    }
    ON_BLOCK_EXIT([&] {
        shard_role_details::getRecoveryUnit(opCtx)->setPrepareConflictBehavior(originalBehavior);
    });

    // Exempt waiting for storage ticket acquisition in order to avoid starving upstream requests
    // waiting for durability. SERVER-60682 is an example with more pending prepared transactions
    // than storage tickets; the transaction coordinator could not persist the decision and had to
    // unnecessarily wait for prepared transactions to expire to make forward progress.
    ScopedAdmissionPriority<ExecutionAdmissionContext> setTicketAquisition(
        opCtx, AdmissionContext::Priority::kExempt);

    // The locks necessary to write to the oplog truncate after point's collection and read from the
    // oplog collection must be taken up front so that the mutex can also be taken around both
    // operations without causing deadlocks.
    AutoGetCollection autoTruncateColl(opCtx, _oplogTruncateAfterPointNss, MODE_IX);
    AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
    std::lock_guard<std::mutex> lk(_refreshOplogTruncateAfterPointMutex);

    // Update the oplogTruncateAfterPoint to the storage engine's reported oplog timestamp with no
    // holes behind it in-memory (only, not on disk, despite the name).
    auto truncateTimestamp = _storageInterface->getAllDurableTimestamp(opCtx->getServiceContext());

    if (_lastNoHolesOplogTimestamp && truncateTimestamp == _lastNoHolesOplogTimestamp) {
        invariant(_lastNoHolesOplogOpTimeAndWallTime);
        // Return the last durable no-holes oplog entry. Nothing has changed in the system yet.
        return _lastNoHolesOplogOpTimeAndWallTime;
    } else if (truncateTimestamp != Timestamp(StorageEngine::kMinimumTimestamp)) {
        // Throw write interruption errors up to the caller so that durability attempts can be
        // retried.
        uassertStatusOK(_setOplogTruncateAfterPoint(*autoTruncateColl, opCtx, truncateTimestamp));
    } else {
        // The all_durable timestamp has not yet been set: there have been no oplog writes since
        // this server instance started up. In this case, we will return the current
        // oplogTruncateAfterPoint without updating it, since there's nothing to update.
        truncateTimestamp = getOplogTruncateAfterPoint(opCtx);

        // A primary cannot have an unset oplogTruncateAfterPoint because it is initialized on
        // step-up.
        invariant(!truncateTimestamp.isNull());
    }

    // Reset the snapshot so that it is ensured to see the latest oplog entries.
    shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();

    // Fetch the oplog entry <= timestamp. all_durable may be set to a value between oplog entries.
    // We need an oplog entry in order to return term and wallclock time for an OpTimeAndWallTime
    // result.
    _lastNoHolesOplogOpTimeAndWallTime =
        _storageInterface->findOplogOpTimeLessThanOrEqualToTimestampRetryOnWCE(
            opCtx, oplogRead.getCollection(), truncateTimestamp);

    // The truncate point moves the Durable timestamp forward, so it should always exist in the
    // oplog.
    invariant(_lastNoHolesOplogOpTimeAndWallTime,
              "Found no oplog entry lte " + truncateTimestamp.toString());

    // Note: the oplogTruncateAfterPoint is written to disk and updated periodically with WT's
    // all_durable timestamp, which tracks the oplog no holes point. The oplog entry associated with
    // the no holes point is sent along to replication (the return value here) to update their
    // durable timestamp. Since the WT all_durable timestamp doesn't always match a particular oplog
    // entry (it can be momentarily between oplog entry timestamps), _lastNoHolesOplogTimestamp
    // tracks the oplog entry so as to ensure we send out all updates before desisting until new
    // operations occur.
    _lastNoHolesOplogTimestamp = _lastNoHolesOplogOpTimeAndWallTime->opTime.getTimestamp();

    // Pass the _lastNoHolesOplogTimestamp timestamp down to the storage layer to prevent oplog
    // history lte to oplogTruncateAfterPoint from being entirely deleted. There should always be a
    // single oplog entry lte to the oplogTruncateAfterPoint. Otherwise there will not be a valid
    // oplog entry with which to update the caller.
    _storageInterface->setPinnedOplogTimestamp(opCtx, _lastNoHolesOplogTimestamp.value());

    return _lastNoHolesOplogOpTimeAndWallTime;
}

Status ReplicationConsistencyMarkersImpl::initInternalCollections(OperationContext* opCtx) {
    std::vector<NamespaceString> collections = {_oplogTruncateAfterPointNss, _minValidNss};
    // When the persistence provider mandates replicated RecordIds, membership is the fixed
    // sentinel and no marker is ever stored, so the collection is never created or cleared.
    if (!rss::ReplicatedStorageService::get(opCtx)
             .getPersistenceProvider()
             .shouldUseReplicatedRecordIds()) {
        // (Ignore FCV check) the flag cannot be toggled at runtime, so the parameter value is the
        // whole decision, and FCV may be uninitialized when this runs at startup.
        if (gFeatureFlagRecordIdsReplicated.isEnabledAndIgnoreFCVUnsafe()) {
            // The recordIdsGroupId collection is created here, untimestamped like the others, so
            // that it exists on every node before any fencing entry is written or applied.
            collections.push_back(_recordIdsGroupIdNss);
        } else {
            // A node starting with the flag off must not carry a groupId from a previous flag-on
            // lifetime into replication: it ignores recordIds, and a stale marker would resurface
            // as membership if the flag were re-enabled on a later restart. The clear is an
            // untimestamped collection drop (see clearRecordIdsGroupId) and a no-op when the
            // collection is absent. The membership cache was already loaded with the stale marker
            // by reloadEffectiveRecordIdsGroupId before this runs, so log the marker being
            // dropped to close that sequence. The read must happen outside the WriteUnitOfWork:
            // the collection acquisition it opens releases the global lock on destruction, which
            // is only legal outside a WriteUnitOfWork.
            if (auto oldMarker = getRecordIdsGroupId(opCtx)) {
                LOGV2(13822400,
                      "Dropping the recordIdsGroupId marker: the recordIdsReplicated feature flag "
                      "is disabled",
                      "groupId"_attr = oldMarker->getGroupId(),
                      "foundingOpTime"_attr = oldMarker->getFoundingOpTime());
            }
            WriteUnitOfWork wuow(opCtx);
            clearRecordIdsGroupId(opCtx, RecordIdsGroupIdClearMode::kUnfenced);
            wuow.commit();
        }
    }
    for (const auto& nss : collections) {
        auto status = _storageInterface->createCollection(opCtx, nss, CollectionOptions());
        if (!status.isOK() && status.code() != ErrorCodes::NamespaceExists) {
            return {ErrorCodes::CannotCreateCollection,
                    str::stream() << "Failed to create collection. Ns: "
                                  << nss.toStringForErrorMsg() << " Error: " << status.toString()};
        }
    }
    return Status::OK();
}

void ReplicationConsistencyMarkersImpl::setInitialSyncIdIfNotSet(OperationContext* opCtx) {
    auto status =
        _storageInterface->createCollection(opCtx, _initialSyncIdNss, CollectionOptions());
    if (!status.isOK() && status.code() != ErrorCodes::NamespaceExists) {
        LOGV2_FATAL(4608500, "Failed to create collection", logAttrs(_initialSyncIdNss));
        fassertFailedWithStatus(4608502, status);
    }

    auto prevId = _storageInterface->findSingleton(opCtx, _initialSyncIdNss);
    if (prevId.getStatus() == ErrorCodes::CollectionIsEmpty) {
        auto doc = BSON("_id" << UUID::gen() << "wallTime"
                              << opCtx->getServiceContext()->getPreciseClockSource()->now());
        fassert(4608503,
                _storageInterface->insertDocument(opCtx,
                                                  _initialSyncIdNss,
                                                  TimestampedBSONObj{doc, Timestamp()},
                                                  OpTime::kUninitializedTerm));
        _initialSyncId = doc;
    } else if (!prevId.isOK()) {
        fassertFailedWithStatus(4608504, prevId.getStatus());
    } else {
        _initialSyncId = prevId.getValue();
    }
}

void ReplicationConsistencyMarkersImpl::clearInitialSyncId(OperationContext* opCtx) {
    fassert(4608501, _storageInterface->dropCollection(opCtx, _initialSyncIdNss));
    _initialSyncId = BSONObj();
}

BSONObj ReplicationConsistencyMarkersImpl::getInitialSyncId(OperationContext* opCtx) {
    if (!_initialSyncId.isEmpty()) {
        return _initialSyncId;
    }

    auto idStatus = _storageInterface->findSingleton(opCtx, _initialSyncIdNss);
    if (idStatus.isOK()) {
        _initialSyncId = idStatus.getValue();
        return idStatus.getValue();
    }
    if (idStatus.getStatus() != ErrorCodes::CollectionIsEmpty &&
        idStatus.getStatus() != ErrorCodes::NamespaceNotFound) {
        uassertStatusOK(idStatus);
    }
    return BSONObj();
}

void ReplicationConsistencyMarkersImpl::setRecordIdsGroupId(OperationContext* opCtx,
                                                            const UUID& groupId,
                                                            const OpTime& foundingOpTime) {
    // Document writes to this collection must always be timestamped, so this write must ride on
    // the fencing entry's WriteUnitOfWork and commit at the fencing entry's timestamp.
    invariant(
        shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork(),
        "setRecordIdsGroupId must be called within the fencing entry's WriteUnitOfWork so that "
        "the write is timestamped");
    auto ru = shard_role_details::getRecoveryUnit(opCtx);
    invariant(ru->isTimestamped(),
              "setRecordIdsGroupId must be called within a timestamped WriteUnitOfWork");
    invariant(ru->getTimestamp() == foundingOpTime.getTimestamp(),
              "setRecordIdsGroupId must be called within a WriteUnitOfWork timestamped at the "
              "fencing entry's OpTime");
    _insertRecordIdsGroupId(opCtx, groupId, foundingOpTime);
}

void ReplicationConsistencyMarkersImpl::adoptRecordIdsGroupId(OperationContext* opCtx,
                                                              const UUID& groupId,
                                                              const OpTime& foundingOpTime) {
    // Document writes to this collection must always be timestamped. Adoption happens after the
    // group was founded, so this write commits at or after the founding timestamp.
    invariant(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork(),
              "adoptRecordIdsGroupId must be called within a WriteUnitOfWork so that the write is "
              "timestamped");
    auto ru = shard_role_details::getRecoveryUnit(opCtx);
    invariant(ru->isTimestamped(),
              "adoptRecordIdsGroupId must be called within a timestamped WriteUnitOfWork");
    invariant(ru->getTimestamp() >= foundingOpTime.getTimestamp(),
              "adoptRecordIdsGroupId must be called within a WriteUnitOfWork timestamped at or "
              "after the group's foundingOpTime");
    _insertRecordIdsGroupId(opCtx, groupId, foundingOpTime);
}

void ReplicationConsistencyMarkersImpl::_insertRecordIdsGroupId(OperationContext* opCtx,
                                                                const UUID& groupId,
                                                                const OpTime& foundingOpTime) {
    RecordIdsGroupIdDocument doc;
    doc.set_id(kRecordIdsGroupIdDocId);
    doc.setGroupId(groupId);
    doc.setFoundingOpTime(foundingOpTime);

    // In practice, this lock acquisition on the recordIdsGroupId collection cannot block. The only
    // time a stronger lock acquisition is taken on this namespace is when the collection is
    // created or dropped.
    AllowLockAcquisitionOnTimestampedUnitOfWork allowLockAcquisition(
        shard_role_details::getLocker(opCtx));
    auto collection = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest(_recordIdsGroupIdNss,
                                     PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kWrite),
        MODE_IX);
    invariant(collection.exists(),
              "Writing a recordIdsGroupId requires the recordIdsGroupId collection to have been "
              "created first, see initInternalCollections");

    // A groupId is only ever written while groupless: minted by a groupless primary, or adopted at
    // initial sync completion onto an empty (or cleared) collection. A node that already holds a
    // groupId re-announces it without rewriting it, so writing over an existing document is
    // always a logic error and must fail loudly rather than silently overwrite the membership
    // marker. Scan the record store directly rather than trusting numRecords(), which is cached
    // count metadata that can diverge from the data after an unclean shutdown.
    {
        auto cursor = collection.getCollectionPtr()->getRecordStore()->getCursor(
            opCtx, *shard_role_details::getRecoveryUnit(opCtx));
        invariant(!cursor->next(),
                  "Writing a recordIdsGroupId must not overwrite an existing recordIdsGroupId "
                  "document");
    }
    // An insert failure is an unexpected storage error status, e.g. a DuplicateKey from a
    // racing writer that got past the emptiness check above.
    fassert(13810502,
            collection_internal::insertDocument(opCtx,
                                                collection.getCollectionPtr(),
                                                InsertStatement(doc.toBSON()),
                                                /*opDebug=*/nullptr));
    LOGV2(13992102,
          "Set the recordIdsGroupId marker",
          "groupId"_attr = groupId,
          "foundingOpTime"_attr = foundingOpTime);

    // Publish the new membership to the in-memory cache only once the marker write commits, so
    // hot-path readers of getEffectiveRecordIdsGroupId never observe an uncommitted mint and an
    // aborted WriteUnitOfWork leaves the cache untouched. The collection lock acquired above is
    // held until the WriteUnitOfWork ends (two-phase locking), so the commit handlers of a mint
    // and a clear (which takes MODE_X) can never be reordered relative to their storage commits.
    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
        [this, membership = RecordIdsGroupMembership{groupId, foundingOpTime}](
            OperationContext*, boost::optional<Timestamp>) {
            auto lk = _effectiveRecordIdsGroupIdMutex.writeLock();
            _effectiveRecordIdsGroupId.emplace(membership);
        });
}

boost::optional<RecordIdsGroupIdDocument> ReplicationConsistencyMarkersImpl::getRecordIdsGroupId(
    OperationContext* opCtx) {
    auto result = _storageInterface->findSingleton(opCtx, _recordIdsGroupIdNss);
    if (!result.isOK()) {
        if (result.getStatus() == ErrorCodes::NamespaceNotFound ||
            result.getStatus() == ErrorCodes::CollectionIsEmpty) {
            return boost::none;
        }
        // Fail if there is an error other than the collection being missing or being empty.
        fassertFailedWithStatus(13810503, result.getStatus());
    }

    return RecordIdsGroupIdDocument::parse(result.getValue());
}

boost::optional<RecordIdsGroupMembership>
ReplicationConsistencyMarkersImpl::getEffectiveRecordIdsGroupId(OperationContext* opCtx) const {
    // If the persistence provider requires replicated RecordIds, every node reports the sentinel
    // membership regardless of the persisted marker.
    if (rss::ReplicatedStorageService::get(opCtx)
            .getPersistenceProvider()
            .shouldUseReplicatedRecordIds()) {
        return RecordIdsGroupMembership{UUID::fromCDR(std::array<unsigned char, UUID::kNumBytes>{}),
                                        OpTime()};
    }
    auto lk = _effectiveRecordIdsGroupIdMutex.readLock();
    tassert(13843302,
            "getEffectiveRecordIdsGroupId called before reloadEffectiveRecordIdsGroupId",
            _effectiveRecordIdsGroupId.has_value());
    return *_effectiveRecordIdsGroupId;
}

boost::optional<RecordIdsGroupMembership>
ReplicationConsistencyMarkersImpl::getEffectiveRecordIdsGroupIdIfLoaded(
    OperationContext* opCtx) const {
    // If the persistence provider requires replicated RecordIds, every node reports the sentinel
    // membership regardless of the persisted marker, and without any load.
    if (rss::ReplicatedStorageService::get(opCtx)
            .getPersistenceProvider()
            .shouldUseReplicatedRecordIds()) {
        return RecordIdsGroupMembership{UUID::fromCDR(std::array<unsigned char, UUID::kNumBytes>{}),
                                        OpTime()};
    }
    auto lk = _effectiveRecordIdsGroupIdMutex.readLock();
    if (!_effectiveRecordIdsGroupId.has_value()) {
        // The cache has not been loaded yet because replication startup has not run.
        return boost::none;
    }
    return *_effectiveRecordIdsGroupId;
}

void ReplicationConsistencyMarkersImpl::reloadEffectiveRecordIdsGroupId(OperationContext* opCtx) {
    // If the persistence provider requires replicated RecordIds, getEffectiveRecordIdsGroupId
    // always returns the sentinel membership and never consults the cache, so there is nothing to
    // load.
    if (rss::ReplicatedStorageService::get(opCtx)
            .getPersistenceProvider()
            .shouldUseReplicatedRecordIds()) {
        return;
    }

    boost::optional<RecordIdsGroupMembership> membership;
    if (auto doc = getRecordIdsGroupId(opCtx)) {
        membership = RecordIdsGroupMembership{doc->getGroupId(), doc->getFoundingOpTime()};
    }

    LOGV2(13843301,
          "Loaded Replicated RecordIds group membership",
          "isMember"_attr = membership.has_value(),
          "groupId"_attr = membership ? boost::make_optional(membership->groupId) : boost::none,
          "foundingOpTime"_attr =
              membership ? boost::make_optional(membership->foundingOpTime) : boost::none);

    auto lk = _effectiveRecordIdsGroupIdMutex.writeLock();
    _effectiveRecordIdsGroupId.emplace(std::move(membership));
}

void ReplicationConsistencyMarkersImpl::clearRecordIdsGroupId(OperationContext* opCtx,
                                                              RecordIdsGroupIdClearMode mode) {
    invariant(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork(),
              "clearRecordIdsGroupId must be called within a WriteUnitOfWork");
    auto ru = shard_role_details::getRecoveryUnit(opCtx);

    if (mode == RecordIdsGroupIdClearMode::kFenced) {
        // A fenced clear deletes the document at the fencing entry's timestamp and leaves the
        // collection in place.

        // Publish the cleared membership to the in-memory cache only once the delete commits (see
        // setRecordIdsGroupId). This is registered before the early returns below so that the
        // cache is cleared even when there is nothing to delete.
        ru->onCommit([this](OperationContext*, boost::optional<Timestamp>) {
            auto lk = _effectiveRecordIdsGroupIdMutex.writeLock();
            // Loaded, and not a member. Assigning boost::none would mark it unloaded instead.
            _effectiveRecordIdsGroupId.emplace(boost::none);
        });

        AllowLockAcquisitionOnTimestampedUnitOfWork allowLockAcquisition(
            shard_role_details::getLocker(opCtx));
        auto collection = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(_recordIdsGroupIdNss,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kWrite),
            MODE_IX);
        if (!collection.exists()) {
            // Nothing to delete: the collection is absent, for example on a node running with
            // the feature flag off, where it is never created.
            return;
        }
        const auto& collectionPtr = collection.getCollectionPtr();
        auto idIndex = collectionPtr->getIndexCatalog()->findIdIndex(opCtx);
        invariant(idIndex, "The recordIdsGroupId collection must have an _id index");
        auto recordId = idIndex->accessMethod()->asSortedData()->findSingle(
            opCtx, *ru, collectionPtr, idIndex, BSON("_id" << kRecordIdsGroupIdDocId));
        if (recordId.isNull()) {
            // Nothing to delete: the document is absent.
            return;
        }
        {
            // The marker lives in an unreplicated local collection: the delete rides the fencing
            // entry's replication instead of producing an oplog entry of its own. Declaring the
            // delete unreplicated is what allows the OpObserver notification that deleteDocument
            // always issues to nest inside the fencing entry's observer chain on a replicated
            // write, where ReservedTimes otherwise forbids recursion.
            repl::UnreplicatedWritesBlock unreplicated(opCtx);
            collection_internal::deleteDocument(opCtx,
                                                collectionPtr,
                                                kUninitializedStmtId,
                                                recordId,
                                                /*opDebug=*/nullptr);
        }
        LOGV2(13992100,
              "Cleared the recordIdsGroupId marker at the fencing entry's timestamp",
              "timestamp"_attr = ru->getTimestamp());
        return;
    }

    // An unfenced clear drops the whole collection, untimestamped like its creation (see above).
    // Dropping a collection that does not exist is a no-op. This mirrors
    // StorageInterfaceImpl::dropCollection minus its WriteUnitOfWork.

    // Publish the cleared membership to the in-memory cache only once the drop commits (see
    // setRecordIdsGroupId). This is registered before the early return below so that the cache is
    // cleared even when there is nothing to drop.
    ru->onCommit([this](OperationContext*, boost::optional<Timestamp>) {
        auto lk = _effectiveRecordIdsGroupIdMutex.writeLock();
        // Loaded, and not a member. Assigning boost::none would mark it unloaded instead.
        _effectiveRecordIdsGroupId.emplace(boost::none);
    });

    AutoGetDb autoDb(opCtx, _recordIdsGroupIdNss.dbName(), MODE_IX);
    if (!autoDb.getDb()) {
        // Database does not exist, so there is nothing to do.
        return;
    }
    Lock::CollectionLock collLock(opCtx, _recordIdsGroupIdNss, MODE_X);
    fassert(13810504, autoDb.getDb()->dropCollectionEvenIfSystem(opCtx, _recordIdsGroupIdNss));
    LOGV2(13992101, "Dropped the recordIdsGroupId collection");
}

void ReplicationConsistencyMarkersImpl::ensureFastCountOnRecordIdsGroupId(OperationContext* opCtx) {
    LOGV2_DEBUG(14231500,
                3,
                "Updating cached fast-count on recordIdsGroupId collection in case a reverted "
                "mint or clear caused it to become incorrect",
                "recordIdsGroupIdNamespace"_attr = _recordIdsGroupIdNss);

    auto result = _storageInterface->findSingleton(opCtx, _recordIdsGroupIdNss);

    if (result.getStatus() == ErrorCodes::NamespaceNotFound) {
        return;
    }

    if (result.getStatus() == ErrorCodes::CollectionIsEmpty) {
        // A mint reverted by rollback-to-stable can leave the count set to one with no document.
        invariant(_storageInterface->setCollectionCount(opCtx, _recordIdsGroupIdNss, 0));
        return;
    }

    if (result.getStatus() == ErrorCodes::TooManyMatchingDocuments) {
        fassert(14231501,
                {result.getStatus().code(),
                 str::stream()
                     << "More than one document was found in the '"
                     << NamespaceString::kDefaultRecordIdsGroupIdNamespace.toStringForErrorMsg()
                     << "' collection. The collection holds a singleton marker and is "
                        "only written through setRecordIdsGroupId."});
    }
    fassert(14231502, result.getStatus());

    // A clear reverted by rollback-to-stable can resurrect the document while leaving the count
    // at zero. We can safely set a count of one. We know that we only ever write one document,
    // and the success of findSingleton above confirms only one document exists in the collection.
    invariant(_storageInterface->setCollectionCount(opCtx, _recordIdsGroupIdNss, 1));
}

}  // namespace repl
}  // namespace mongo
