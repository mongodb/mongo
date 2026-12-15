// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/oplog.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/init.h"  // IWYU pragma: keep
#include "mongo/base/initializer.h"
#include "mongo/bson/bson_validate.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/util/bson_extract.h"
#include "mongo/client/read_preference.h"
#include "mongo/crypto/oplog_key_entry_handler.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/change_stream_pre_images_collection_manager.h"
#include "mongo/db/client.h"
#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/commands.h"
#include "mongo/db/curop.h"
#include "mongo/db/database_name.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index/index_constants.h"
#include "mongo/db/index_builds/index_build_oplog_entry.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/index_builds/index_builds_manager.h"
#include "mongo/db/index_builds/primary_driven/enabled.h"
#include "mongo/db/index_builds/primary_driven/util.h"
#include "mongo/db/index_names.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/op_observer/batched_write_context.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_util.h"
#include "mongo/db/pipeline/change_stream_preimage_gen.h"
#include "mongo/db/profile_settings.h"
#include "mongo/db/query/collation/collation_index_key.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/write_ops/delete.h"
#include "mongo/db/query/write_ops/delete_request_gen.h"
#include "mongo/db/query/write_ops/update.h"
#include "mongo/db/query/write_ops/update_request.h"
#include "mongo/db/query/write_ops/update_result.h"
#include "mongo/db/query/write_ops/write_ops_parsers.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/apply_ops.h"
#include "mongo/db/repl/container_oplog_entry_gen.h"
#include "mongo/db/repl/create_oplog_entry_gen.h"
#include "mongo/db/repl/dbcheck/dbcheck.h"
#include "mongo/db/repl/image_collection_entry_gen.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/internode_validation_metrics.h"
#include "mongo/db/repl/local_oplog_info.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/repl/repl_settings.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/set_multikey_metadata_oplog_entry_gen.h"
#include "mongo/db/repl/timestamp_block.h"
#include "mongo/db/repl/transaction_oplog_application.h"
#include "mongo/db/repl/truncate_range_oplog_entry_gen.h"
#include "mongo/db/replicated_fast_count/init_replicated_fast_count_oplog_entry_gen.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_op_observer.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_uncommitted_changes.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_validator.h"
#include "mongo/db/rss/persistence_provider.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/shard_role/ddl/coll_mod_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/backwards_compatible_collection_options_util.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/coll_mod.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_catalog/database.h"
#include "mongo/db/shard_role/shard_catalog/database_holder.h"
#include "mongo/db/shard_role/shard_catalog/db_raii.h"
#include "mongo/db/shard_role/shard_catalog/document_validation.h"
#include "mongo/db/shard_role/shard_catalog/drop_collection.h"
#include "mongo/db/shard_role/shard_catalog/drop_database.h"
#include "mongo/db/shard_role/shard_catalog/drop_indexes.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_catalog/rename_collection.h"
#include "mongo/db/shard_role/shard_catalog/set_multikey_metadata_oplog_helpers.h"
#include "mongo/db/shard_role/shard_catalog/uncommitted_catalog_updates.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/stats/opcounters.h"
#include "mongo/db/stats/server_write_concern_metrics.h"
#include "mongo/db/storage/checkpointer.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/oplog_truncation_stats.h"
#include "mongo/db/storage/record_data.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/sorted_data_interface.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/timeseries/upgrade_downgrade_viewless_timeseries.h"
#include "mongo/db/timeseries/upgrade_downgrade_viewless_timeseries_oplog_entry_gen.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/db/update/document_diff_calculator.h"
#include "mongo/db/update/update_util.h"
#include "mongo/db/version_context.h"
#include "mongo/db/versioning_protocol/shard_version.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/platform/compiler.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/file.h"
#include "mongo/util/overloaded_visitor.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/serialization_context.h"
#include "mongo/util/static_immortal.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"
#include "mongo/util/timer.h"
#include "mongo/util/version/releases.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

#include <boost/cstdint.hpp>
#include <boost/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication

namespace mongo {

using namespace std::string_literals;

using IndexVersion = IndexDescriptor::IndexVersion;

namespace repl {
namespace {
using namespace std::literals::string_view_literals;

// Failpoint to block oplog application after receiving an IndexBuildAlreadyInProgress error.
MONGO_FAIL_POINT_DEFINE(hangAfterIndexBuildConflict);

// Flips the low bit of the computed document validation hash on a secondary to test mismatch
// handling.
MONGO_FAIL_POINT_DEFINE(skewStandbyDocumentValidationHash);

void abortIndexBuilds(OperationContext* opCtx,
                      const OplogEntry::CommandType& commandType,
                      const NamespaceString& nss,
                      const std::string& reason) {
    auto indexBuildsCoordinator = IndexBuildsCoordinator::get(opCtx);
    if (commandType == OplogEntry::CommandType::kDropDatabase) {
        indexBuildsCoordinator->abortDatabaseIndexBuilds(opCtx, nss.dbName(), reason);
    } else if (commandType == OplogEntry::CommandType::kDrop ||
               commandType == OplogEntry::CommandType::kDropIndexes ||
               commandType == OplogEntry::CommandType::kCollMod ||
               commandType == OplogEntry::CommandType::kRenameCollection) {
        const boost::optional<UUID> collUUID =
            CollectionCatalog::get(opCtx)->lookupUUIDByNSS(opCtx, nss);
        invariant(collUUID);

        indexBuildsCoordinator->abortCollectionIndexBuilds(opCtx, nss, *collUUID, reason);
    }
}

std::string_view getInvalidatingReason(const OplogApplication::Mode mode,
                                       const bool isDataConsistent) {
    if (mode == OplogApplication::Mode::kInitialSync) {
        return "initial sync"sv;
    } else if (!isDataConsistent) {
        return "minvalid suggests inconsistent snapshot"sv;
    }

    return ""sv;
}

boost::optional<CreateCollCatalogIdentifier> extractReplicatedCatalogIdentifier(
    OperationContext* opCtx, const OplogEntry& oplogEntry) {
    auto& o2 = oplogEntry.getObject2();
    if (!o2 ||
        !shouldReplicateLocalCatalogIdentifiers(
            rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider())) {
        // Either no catalog identifier information was provided, or replicated local catalog
        // identifiers are not supported.
        return boost::none;
    }

    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto parsedO2 = repl::CreateOplogEntryO2::parse(*o2, IDLParserContext("createOplogEntryO2"));
    const auto& catalogId = parsedO2.getCatalogId();
    auto replicatedIdent = parsedO2.getIdent();
    auto replicatedIdIndexIdent = parsedO2.getIdIndexIdent();

    uassert(
        ErrorCodes::InvalidOptions,
        fmt::format("'ident' field must contain a valid ident tag but got '{}'", replicatedIdent),
        ident::validateTag(replicatedIdent));
    uassert(ErrorCodes::InvalidOptions,
            fmt::format("'idIndexIdent' field must contain a valid ident tag but got '{}'",
                        *replicatedIdIndexIdent),
            !replicatedIdIndexIdent || ident::validateTag(*replicatedIdIndexIdent));

    const auto& ident =
        storageEngine->generateNewCollectionIdent(oplogEntry.getNss().dbName(), replicatedIdent);
    const auto& idIndexIdent = replicatedIdIndexIdent
        ? boost::optional<std::string>(storageEngine->generateNewIndexIdent(
              oplogEntry.getNss().dbName(), replicatedIdIndexIdent))
        : boost::none;

    return CreateCollCatalogIdentifier{
        .catalogId = catalogId, .ident = ident, .idIndexIdent = idIndexIdent};
}

// Records an entry that carries a document hash but no size delta. The primary folds such an entry
// against a zero size and count, so this node does the same.
void recordHashOnlyDelta(UUID uuid,
                         const OplogEntry& op,
                         boost::optional<CollectionHash> localHash) {
    // TODO(SERVER-138104): Add a metric for entries carrying a document hash with no size delta.
    static StaticImmortal<logv2::SeveritySuppressor> logSeverity{
        Seconds{1}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
    LOGV2_DEBUG(13629800,
                (*logSeverity)().toInt(),
                "Unexpected input: Size metadata carries a document hash with no size delta",
                logAttrs(op.getNss()),
                "opTime"_attr = op.getOpTime(),
                "oplogEntry"_attr = redact(op.toBSONForLogging()));
    // The primary only folds such an entry into the collection its UUID names.
    if (!op.getUuid()) {
        return;
    }
    replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
        uuid,
        op.getOpTime().getTimestamp(),
        ReplicatedMetadataDelta{
            .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                         .hash = localHash},
            .state = DDLState::kNone});
}

void recordSingleInsertDelta(UUID uuid,
                             const OplogEntry& op,
                             const BSONObj& o,
                             boost::optional<CollectionHash> localHash) {
    const auto& insertSizeMeta = op.getDurableReplOperation().getSizeMetadata();
    if (insertSizeMeta) {
        if (const auto* singleOpMeta = std::get_if<SingleOpSizeMetadata>(&insertSizeMeta.value());
            singleOpMeta && singleOpMeta->getSz().has_value()) {
            replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
                uuid,
                op.getOpTime().getTimestamp(),
                ReplicatedMetadataDelta{
                    .metadata = {.sizeCount = CollectionSizeCount{.size = o.objsize(), .count = 1},
                                 .hash = localHash},
                    .state = DDLState::kNone});
        } else if (singleOpMeta && singleOpMeta->getH()) {
            recordHashOnlyDelta(uuid, op, localHash);
        }
    }
}

void recordGroupedInsertDelta(UUID uuid,
                              const std::vector<InsertStatement>& insertObjs,
                              const std::vector<ApplierOperation>& insertOps,
                              const std::vector<boost::optional<CollectionHash>>& localHashes) {
    invariant(localHashes.empty() || localHashes.size() == insertOps.size());
    for (size_t i = 0; i < insertObjs.size(); ++i) {
        recordSingleInsertDelta(uuid,
                                *insertOps[i],
                                insertObjs[i].doc,
                                localHashes.empty() ? boost::none : localHashes[i]);
    }
}

void recordDdlDelta(const ApplierOperation& op) {
    switch (op->getCommandType()) {
        case OplogEntry::CommandType::kCreate:
            invariant(op->getUuid(), "Collection create oplog entries carry a UUID");
            replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
                *op->getUuid(),
                op->getOpTime().getTimestamp(),
                ReplicatedMetadataDelta{
                    .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                 .hash = kEmptyCollectionValidationHash},
                    .state = DDLState::kCreated});
            break;
        case OplogEntry::CommandType::kDrop:
            invariant(op->getUuid(), "Collection drop oplog entries carry a UUID");
            replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
                *op->getUuid(),
                op->getOpTime().getTimestamp(),
                ReplicatedMetadataDelta{
                    .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                 .hash = boost::none},
                    .state = DDLState::kDropped});
            break;
        case OplogEntry::CommandType::kRenameCollection:
            // A collection can be renamed without dropping the target. If the target was dropped,
            // the validator needs to expect the container delete in the primary's checkpoint by
            // recording a drop here. Otherwise, the validator does not need to do anything special
            // because the UUID of the old and new collection is the same.
            if (auto swDropTargetUUID = UUID::parse(op->getObject().getField("dropTarget"));
                swDropTargetUUID.isOK()) {
                replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
                    swDropTargetUUID.getValue(),
                    op->getOpTime().getTimestamp(),
                    ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                     .hash = boost::none},
                        .state = DDLState::kDropped});
            }
            break;
        default:
            // We deliberately do not record other commands (truncateRange, dropDatabase,
            // etc.). truncateRange is ineligible for replicated metadata
            // tracking except for the oplog, and the SizeCountCheckpointValidator excludes the
            // oplog from validation. The primary does not use the other commands to compute its
            // replicated metadata checkpoint, so the standby does not need to record them for
            // validation later.
            break;
    }
}
}  // namespace

namespace internal {
Status insertDocumentsForOplog(OperationContext* opCtx,
                               const CollectionPtr& oplogCollection,
                               std::vector<Record>* records,
                               const std::vector<Timestamp>& timestamps) {
    invariant(shard_role_details::getLocker(opCtx)->isWriteLocked());

    Status status = oplogCollection->getRecordStore()->insertRecords(
        opCtx, *shard_role_details::getRecoveryUnit(opCtx), records, timestamps);
    if (!status.isOK())
        return status;

    const size_t nRecords = records->size();
    int64_t totalLength = 0;
    for (size_t i = 0; i < nRecords; ++i) {
        totalLength += (*records)[i].data.size();
    }

    if (isReplicatedFastCountEnabled(opCtx)) {
        UncommittedFastCountChanges::record(
            opCtx,
            oplogCollection->ns(),
            oplogCollection->uuid(),
            UncommittedFastCountChange{
                .delta = {.size = totalLength, .count = static_cast<int64_t>(nRecords)},
                .recordStore = oplogCollection->getRecordStore(),
            });
    }

    if (auto* checkpointer = Checkpointer::get(opCtx)) {
        checkpointer->notifyOplogWrite(totalLength);
    }

    // Truncate markers may be absent while the async thread is generating markers (e.g., during
    // step-up or after startup). During that window this per-insert marker accounting below is
    // skipped, so inserts that occur then would not be accounted for.
    if (auto truncateMarkers = LocalOplogInfo::get(opCtx)->getTruncateMarkers()) {
        // records[nRecords - 1] is the record in the oplog with the highest recordId.
        auto wall = [&] {
            BSONObj obj = (*records)[nRecords - 1].data.toBson();
            BSONElement ele = obj[repl::DurableOplogEntry::kWallClockTimeFieldName];
            if (!ele) {
                // This shouldn't happen in normal cases, but this is needed because some tests do
                // not add wall clock times. Note that, with this addition, it's possible that the
                // oplog may grow larger than expected if --oplogMinRetentionHours is set.
                return Date_t::now();
            } else {
                return ele.Date();
            }
        }();

        auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
        truncateMarkers->updateCurrentMarkerAfterInsertOnCommit(
            opCtx,
            totalLength,
            (*records)[nRecords - 1].id,
            wall,
            nRecords,
            provider.supportsAsyncOplogMarkerGeneration());
    }

    // We do not need to notify capped waiters, as we have not yet updated oplog visibility, so
    // these inserts will not be visible.  When visibility updates, it will notify capped
    // waiters.
    return Status::OK();
}
}  // namespace internal

void createIndexForApplyOps(OperationContext* opCtx,
                            const BSONObj& indexSpec,
                            const boost::optional<BSONObj>& indexMetadata,
                            const NamespaceString& indexNss,
                            OplogApplication::Mode mode) {
    // Uncommitted collections support creating indexes using relaxed locking if they are part of a
    // multi-document transaction.
    invariant(
        shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(indexNss, MODE_X) ||
            (UncommittedCatalogUpdates::get(opCtx).isCreatedCollection(opCtx, indexNss) &&
             shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(indexNss, MODE_IX) &&
             opCtx->inMultiDocumentTransaction()),
        str::stream() << "isCollectionLockedForModeX: "
                      << shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(indexNss,
                                                                                         MODE_X)
                      << ", isCreatedCollection: "
                      << UncommittedCatalogUpdates::get(opCtx).isCreatedCollection(opCtx, indexNss)
                      << ", isCollectionLockedForModeIX: "
                      << shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(indexNss,
                                                                                         MODE_IX)
                      << ", inMultiDocumentTransaction: " << opCtx->inMultiDocumentTransaction());

    // Check if collection exists.
    auto databaseHolder = DatabaseHolder::get(opCtx);
    auto db = databaseHolder->getDb(opCtx, indexNss.dbName());
    // TODO(SERVER-103411): Investigate usage validity of CollectionPtr::CollectionPtr_UNSAFE
    auto indexCollection = CollectionPtr::CollectionPtr_UNSAFE(
        db ? CollectionCatalog::get(opCtx)->lookupCollectionByNamespace(opCtx, indexNss) : nullptr);
    uassert(ErrorCodes::NamespaceNotFound,
            str::stream() << "Failed to create index due to missing collection: "
                          << indexNss.toStringForErrorMsg(),
            indexCollection);

    OpCounters* opCountersToUse =
        opCtx->writesAreReplicated() ? &globalOpCounters() : &replOpCounters();
    opCountersToUse->gotInsert();
    if (opCtx->writesAreReplicated()) {
        ServerWriteConcernMetrics::get(opCtx)->recordWriteConcernForInsert(
            opCtx->getWriteConcern());
    }

    // Check for conflict with two-phase index builds during initial sync. It is possible that
    // this index may have been dropped and recreated after inserting documents into the collection.
    if (OplogApplication::Mode::kInitialSync == mode) {
        auto indexCatalog = indexCollection->getIndexCatalog();
        Status canCreate = indexCatalog->canCreateIndex(opCtx, indexCollection, indexSpec);
        if (ErrorCodes::IndexBuildAlreadyInProgress == canCreate) {
            LOGV2(4924900,
                  "Index build: already in progress during initial sync",
                  logAttrs(indexNss),
                  "uuid"_attr = indexCollection->uuid(),
                  "spec"_attr = indexSpec);
            return;
        }
    }

    // This function should not be used outside oplog application. We should be able to always set
    // the index build constraints to kRelax.
    invariant(ReplicationCoordinator::get(opCtx)->shouldRelaxIndexConstraints(opCtx, indexNss),
              str::stream() << "Unexpected result from shouldRelaxIndexConstraints - ns: "
                            << indexNss.toStringForErrorMsg() << "; uuid: "
                            << indexCollection->uuid() << "; original index spec: " << indexSpec);

    // Run single-phase builds synchronously with oplog batch application.
    //
    // Single phase builds are only used for empty collections, and to rebuild indexes admin.system
    // collections. See SERVER-47439.
    IndexBuildsCoordinator::updateCurOpOpDescription(opCtx, indexNss, {indexSpec});
    auto collUUID = indexCollection->uuid();

    IndexBuildInfo indexBuildInfo = [&] {
        auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
        if (!indexMetadata ||
            !shouldReplicateLocalCatalogIdentifiers(
                rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider())) {
            return IndexBuildInfo(indexSpec, *storageEngine, indexCollection->ns().dbName());
        }

        auto parsedIndexMetadata = repl::CreateIndexesOplogEntryO2::parse(
            *indexMetadata, IDLParserContext("createIndexesOplogEntryO2"));
        auto replicatedIndexIdent = parsedIndexMetadata.getIndexIdent();
        uassert(ErrorCodes::BadValue,
                "Failed to create index because 'indexIdent' field in metadata o2 was "
                "invalid: " +
                    indexMetadata->toString(),
                ident::validateTag(replicatedIndexIdent));

        auto indexIdent =
            storageEngine->generateNewIndexIdent(indexNss.dbName(), replicatedIndexIdent);
        IndexBuildInfo indexBuildInfo(indexSpec, indexIdent, *storageEngine);
        return indexBuildInfo;
    }();

    auto indexBuildsCoordinator = IndexBuildsCoordinator::get(opCtx);
    indexBuildsCoordinator->createIndex(
        opCtx, collUUID, indexBuildInfo, IndexBuildsManager::IndexConstraints::kRelax);
}

/**
 * @param dataImage can be BSONObj::isEmpty to signal the node is in initial sync and must
 *                  invalidate relevant image collection data.
 */
void writeToImageCollectionIfNeeded(OperationContext* opCtx,
                                    const LogicalSessionId& sessionId,
                                    const TxnNumber txnNum,
                                    const Timestamp timestamp,
                                    repl::RetryImageEnum imageKind,
                                    const BSONObj& dataImage,
                                    std::string_view invalidatedReason) {
    auto& rss = rss::ReplicatedStorageService::get(opCtx);
    if (!rss.getPersistenceProvider().supportsFindAndModifyImageCollection()) {
        return;
    }

    // In practice, this lock acquisition on kConfigImagesNamespace cannot block. The only time a
    // stronger lock acquisition is taken on this namespace is during step up to create the
    // collection.
    AllowLockAcquisitionOnTimestampedUnitOfWork allowLockAcquisition(
        shard_role_details::getLocker(opCtx));
    auto collection = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest(NamespaceString::kConfigImagesNamespace,
                                     PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kWrite),
        MODE_IX);
    repl::ImageEntry imageEntry;
    imageEntry.set_id(sessionId);
    imageEntry.setTxnNumber(txnNum);
    imageEntry.setTs(timestamp);
    imageEntry.setImageKind(imageKind);
    imageEntry.setImage(dataImage);
    if (dataImage.isEmpty()) {
        imageEntry.setInvalidated(true);
        imageEntry.setInvalidatedReason(invalidatedReason);
    }

    DisableDocumentValidation documentValidationDisabler(
        opCtx, DocumentValidationSettings::kDisableInternalValidation);

    UpdateRequest request;
    request.setNamespaceString(NamespaceString::kConfigImagesNamespace);
    request.setQuery(BSON("_id" << imageEntry.get_id().toBSON()));
    request.setUpsert(true);
    request.setUpdateModification(
        write_ops::UpdateModification::parseFromClassicUpdate(imageEntry.toBSON()));
    request.setFromOplogApplication(true);
    request.setYieldPolicy(PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY);
    // This code path can also be hit by things such as `applyOps.`
    ::mongo::doUpdate(opCtx, collection, request);
}

/* we write to local.oplog.rs:
     { ts : ..., v: ..., op: ..., etc }
   ts: an OpTime timestamp
   v: version
   op:
    "i" insert
    "u" update
    "d" delete
    "c" db cmd
    "n" no op
*/


void logOplogRecords(OperationContext* opCtx,
                     const NamespaceString& nss,
                     std::vector<Record>* records,
                     const std::vector<Timestamp>& timestamps,
                     const CollectionPtr& oplogCollection,
                     OpTime finalOpTime,
                     Date_t wallTime) {
    auto replCoord = ReplicationCoordinator::get(opCtx);
    if (replCoord->getSettings().isReplSet() && !replCoord->canAcceptWritesFor(opCtx, nss)) {
        str::stream ss;
        ss << "logOp() but can't accept write to collection " << nss.toStringForErrorMsg();
        ss << ": entries: " << records->size() << ": [ ";
        for (const auto& record : *records) {
            ss << "(" << record.id << ", " << redact(record.data.toBson()) << ") ";
        }
        ss << "]";
        uasserted(ErrorCodes::NotWritablePrimary, ss);
    }

    Status result = internal::insertDocumentsForOplog(opCtx, oplogCollection, records, timestamps);
    if (!result.isOK()) {
        LOGV2_FATAL(17322, "Write to oplog failed", "error"_attr = result.toString());
    }

    // Set replCoord last optime only after we're sure the WUOW didn't abort and roll back.
    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
        [replCoord, finalOpTime, wallTime](OperationContext* opCtx,
                                           boost::optional<Timestamp> commitTime) {
            if (commitTime) {
                // The `finalOpTime` may be less than the `commitTime` if multiple oplog entries
                // are logging within one WriteUnitOfWork.
                invariant(finalOpTime.getTimestamp() <= *commitTime,
                          str::stream() << "Final OpTime: " << finalOpTime.toString()
                                        << ". Commit Time: " << commitTime->toString());
            }

            // Optimes on the primary should always represent consistent database states.
            replCoord->setMyLastAppliedAndLastWrittenOpTimeAndWallTimeForward(
                {finalOpTime, wallTime});

            // We set the last op on the client to 'finalOpTime', because that contains the
            // timestamp of the operation that the client actually performed.
            ReplClientInfo::forClient(opCtx->getClient()).setLastOp(opCtx, finalOpTime);
        });
}

OpTime logOp(OperationContext* opCtx, MutableOplogEntry* oplogEntry) {
    addDestinedRecipient.execute([&](const BSONObj& data) {
        auto recipient = data["destinedRecipient"].String();
        oplogEntry->setDestinedRecipient(boost::make_optional<ShardId>({recipient}));
    });
    // All collections should have UUIDs now, so all insert, update, and delete oplog entries should
    // also have uuids. Some no-op (n) and command (c) entries may still elide the uuid field.
    // Container operations (ci/cd) are not collection-scoped and do not carry a UUID.
    invariant(oplogEntry->getUuid() || oplogEntry->getOpType() == OpTypeEnum::kNoop ||
                  oplogEntry->getOpType() == OpTypeEnum::kCommand ||
                  oplogEntry->getOpType() == OpTypeEnum::kKeyMaterial ||
                  oplogEntry->getOpType() == OpTypeEnum::kCMKRotation ||
                  DurableOplogEntry::isContainerOpType(oplogEntry->getOpType()),
              str::stream() << "Expected uuid for logOp with oplog entry: "
                            << redact(oplogEntry->toBSON()));

    auto replCoord = ReplicationCoordinator::get(opCtx);
    // For commands, the test below is on the command ns and therefore does not check for
    // specific namespaces such as system.profile. This is the caller's responsibility.
    if (replCoord->isOplogDisabledFor(opCtx, oplogEntry->getNss())) {
        uassert(ErrorCodes::IllegalOperation,
                str::stream() << "retryable writes is not supported for unreplicated ns: "
                              << oplogEntry->getNss().toStringForErrorMsg(),
                oplogEntry->getStatementIds().empty());
        return {};
    }

    // TODO SERVER-51301 to remove this block for kNoop, not kKeyMaterial or kCMKRotation.
    if (oplogEntry->getOpType() == repl::OpTypeEnum::kNoop ||
        oplogEntry->getOpType() == repl::OpTypeEnum::kKeyMaterial ||
        oplogEntry->getOpType() == repl::OpTypeEnum::kCMKRotation) {
        shard_role_details::getRecoveryUnit(opCtx)->ignoreAllMultiTimestampConstraints();
    }

    // Use OplogAccessMode::kLogOp to avoid recursive locking.
    AutoGetOplogFastPath oplogWrite(opCtx, OplogAccessMode::kLogOp);
    auto oplogInfo = oplogWrite.getOplogInfo();

    // If an OpTime is not specified (i.e. isNull), a new OpTime will be assigned to the oplog entry
    // within the WUOW. If a new OpTime is assigned, it needs to be reset back to a null OpTime
    // before exiting this function so that the same oplog entry instance can be reused for logOp()
    // again. For example, if the WUOW gets aborted within a writeConflictRetry loop, we need to
    // reset the OpTime to null so a new OpTime will be assigned on retry.
    OplogSlot slot = oplogEntry->getOpTime();
    ScopeGuard resetOpTimeGuard([&, resetOpTimeOnExit = bool(slot.isNull())] {
        if (resetOpTimeOnExit)
            oplogEntry->setOpTime(OplogSlot());
    });

    WriteUnitOfWork wuow(opCtx);
    if (slot.isNull()) {
        slot = oplogInfo->getNextOpTimes(opCtx, 1U)[0];
        // It would be better to make the oplogEntry a const reference. But because in some cases, a
        // new OpTime needs to be assigned within the WUOW as explained earlier, we instead pass
        // oplogEntry by pointer and reset the OpTime to null using a ScopeGuard.
        oplogEntry->setOpTime(slot);
    }

    const auto& oplog = oplogWrite.getCollection();
    auto wallClockTime = oplogEntry->getWallClockTime();

    auto bsonOplogEntry = oplogEntry->toBSON();
    // The storage engine will assign the RecordId based on the "ts" field of the oplog entry, see
    // record_id_helpers::extractKey.
    std::vector<Record> records{
        {RecordId(), RecordData(bsonOplogEntry.objdata(), bsonOplogEntry.objsize())}};
    std::vector<Timestamp> timestamps{slot.getTimestamp()};
    logOplogRecords(opCtx, oplogEntry->getNss(), &records, timestamps, oplog, slot, wallClockTime);
    wuow.commit();
    return slot;
}

void appendOplogEntryChainInfo(OperationContext* opCtx,
                               MutableOplogEntry* oplogEntry,
                               OplogLink* oplogLink,
                               const std::vector<StmtId>& stmtIds) {
    invariant(!stmtIds.empty());

    // Not a retryable write.
    if (stmtIds.front() == kUninitializedStmtId) {
        // If the statement id is uninitialized, it must be the only one. There cannot also be
        // initialized statement ids.
        invariant(stmtIds.size() == 1);
        return;
    }

    const auto txnParticipant = TransactionParticipant::get(opCtx);
    invariant(txnParticipant);
    oplogEntry->setSessionId(opCtx->getLogicalSessionId());
    oplogEntry->setTxnNumber(opCtx->getTxnNumber());
    // If this is a multi-operation retryable oplog entry, the statement IDs should not be included
    // because they were included in the individual operations.
    if (oplogLink->multiOpType != MultiOplogEntryType::kLegacyMultiOpType) {
        oplogEntry->setMultiOpType(oplogLink->multiOpType);
    } else {
        oplogEntry->setStatementIds(stmtIds);
    }
    if (oplogLink->prevOpTime.isNull()) {
        oplogLink->prevOpTime = txnParticipant.getLastWriteOpTime();
    }
    oplogEntry->setPrevWriteOpTimeInTransaction(oplogLink->prevOpTime);
}

namespace {
long long getNewOplogSizeBytes(OperationContext* opCtx, const ReplSettings& replSettings) {
    if (replSettings.getOplogSizeBytes() != 0) {
        return replSettings.getOplogSizeBytes();
    }
    /* not specified. pick a default size */
    ProcessInfo pi;
    if (pi.getAddrSize() == 32) {
        const auto sz = 50LL * 1024LL * 1024LL;
        LOGV2_DEBUG(21245, 3, "Choosing oplog size for 32bit system", "oplogSizeBytes"_attr = sz);
        return sz;
    }
    // First choose a minimum size.

#if defined(__APPLE__)
    // typically these are desktops (dev machines), so keep it smallish
    const auto sz = 192 * 1024 * 1024;
    LOGV2_DEBUG(21246, 3, "Choosing oplog size for Apple system", "oplogSizeBytes"_attr = sz);
    return sz;
#else
    long long lowerBound = 0;
    double bytes = 0;
    if (opCtx->getClient()->getServiceContext()->getStorageEngine()->isEphemeral()) {
        // in memory: 50MB minimum size
        lowerBound = 50LL * 1024 * 1024;
        bytes = pi.getMemSizeMB() * 1024 * 1024;
        LOGV2_DEBUG(21247,
                    3,
                    "Ephemeral storage system",
                    "lowerBoundBytes"_attr = lowerBound,
                    "totalMemoryBytes"_attr = bytes);
    } else {
        // disk: 990MB minimum size
        lowerBound = 990LL * 1024 * 1024;
        bytes = File::freeSpace(storageGlobalParams.dbpath);  //-1 if call not supported.
        LOGV2_DEBUG(21248,
                    3,
                    "Disk storage system",
                    "lowerBoundBytes"_attr = lowerBound,
                    "freeSpaceBytes"_attr = bytes);
    }
    long long fivePct = static_cast<long long>(bytes * 0.05);
    auto sz = std::max(fivePct, lowerBound);

    // Round up oplog size to nearest 256 alignment. Ensures that the rollback of the 256-alignment
    // requirement for capped collections that was removed in SERVER-67246 will not impact this
    // important user-hidden collection. Since downgrades are blocked on this alignment check, a
    // fresh install of the server would very likely lead to an inability to downgrade. Keeping the
    // oplog size 256-aligned avoids this altogether.
    long long sz_prior = sz;
    sz += 0xff;
    sz &= 0xffffffffffffff00LL;
    if (sz_prior != sz) {
        LOGV2(7421400,
              "Oplog size is being rounded to nearest 256-byte-aligned size",
              "oldSize"_attr = sz_prior,
              "newSize"_attr = sz);
    }

    // we use 5% of free [disk] space up to 50GB (1TB free)
    const long long upperBound = 50LL * 1024 * 1024 * 1024;
    sz = std::min(sz, upperBound);
    return sz;
#endif
}

}  // namespace

void createOplog(OperationContext* opCtx,
                 const NamespaceString& oplogCollectionName,
                 bool isReplSet,
                 boost::optional<Timestamp> commitTimestamp) {
    Lock::GlobalWrite lk(opCtx);

    // The catalog write is untimestamped unless the caller supplies a commit timestamp. In the
    // untimestamped case, no oplog entry supplies a timestamp because 'local' is unreplicated.
    if (!commitTimestamp) {
        shard_role_details::allowOneUntimestampedWrite(opCtx);
    }

    const auto service = opCtx->getServiceContext();

    const ReplSettings& replSettings = ReplicationCoordinator::get(opCtx)->getSettings();

    AutoStatsTracker statsTracker(opCtx,
                                  oplogCollectionName,
                                  Top::LockType::WriteLocked,
                                  AutoStatsTracker::LogMode::kUpdateTopAndCurOp,
                                  DatabaseProfileSettings::get(service).getDatabaseProfileLevel(
                                      oplogCollectionName.dbName()));
    const Collection* collection =
        CollectionCatalog::get(opCtx)->lookupCollectionByNamespace(opCtx, oplogCollectionName);

    if (collection) {
        if (replSettings.getOplogSizeBytes() != 0) {
            const CollectionOptions& oplogOpts = collection->getCollectionOptions();

            int o = (int)(oplogOpts.cappedSize / (1024 * 1024));
            int n = (int)(replSettings.getOplogSizeBytes() / (1024 * 1024));
            if (n != o) {
                static constexpr char message[] =
                    "Command line oplog size different than existing. See "
                    "http://dochub.mongodb.org/core/increase-oplog";
                LOGV2(
                    21249, message, "commandLineOplogSize"_attr = n, "existingOplogSize"_attr = o);
                uasserted(13257,
                          str::stream() << message << ". Command line oplog size: " << n
                                        << ", existing oplog size: " << o);
            }
        }
        acquireOplogCollectionForLogging(opCtx);
        if (!isReplSet)
            initTimestampFromOplog(opCtx, oplogCollectionName);
        return;
    }

    /* create an oplog collection, if it doesn't yet exist. */
    const auto sz = getNewOplogSizeBytes(opCtx, replSettings);

    LOGV2(21251, "Creating replication oplog", "oplogSizeMB"_attr = (int)(sz / (1024 * 1024)));

    CollectionOptions options;
    options.capped = true;
    options.cappedSize = sz;
    options.autoIndexId = CollectionOptions::NO;

    Database* db = nullptr;
    writeConflictRetry(opCtx, "createCollection", oplogCollectionName, [&] {
        // Declared before the WUOW, so the commit timestamp is cleared after it closes.
        TimestampBlock tsBlock(opCtx, commitTimestamp.value_or(Timestamp()));
        WriteUnitOfWork uow(opCtx);
        // Without a commit timestamp the oplog is created before we have timestamping available,
        // so when using schema epochs we need to explicitly set the epoch. With one, this publishes
        // the new table at the commit timestamp's epoch.
        if (!commitTimestamp) {
            shard_role_details::getRecoveryUnit(opCtx)->setSchemaEpoch(
                KVEngine::kUntimestampedSchemaEpoch);
        }

        if (!db) {
            auto databaseHolder = DatabaseHolder::get(opCtx);
            db = databaseHolder->openDb(opCtx, oplogCollectionName.dbName(), nullptr);
        }
        auto oplog = db->createCollection(opCtx, oplogCollectionName, options);
        invariant(oplog);
        establishOplogRecordStoreForLogging(opCtx, oplog->getRecordStore());
        if (!isReplSet) {
            service->getOpObserver()->onOpMessage(opCtx, BSONObj());
        }
        uow.commit();
    });

    // We cannot guarantee that we have a stable timestamp at this point, but if the persistence
    // provider supports unstable checkpoints, we can take a checkpoint now to avoid any surprising
    // lag later when we try to sync.
    auto& rss = rss::ReplicatedStorageService::get(service);
    if (rss.getPersistenceProvider().supportsUnstableCheckpoints()) {
        service->getStorageEngine()->flushAllFiles(opCtx, /*callerHoldsReadLock=*/false);
    }
}

void createOplog(OperationContext* opCtx) {
    const auto isReplSet = ReplicationCoordinator::get(opCtx)->getSettings().isReplSet();
    createOplog(opCtx, NamespaceString::kRsOplogNamespace, isReplSet);
}

UUID getOplogUuid(OperationContext* opCtx) {
    AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
    const auto& oplogColl = oplogRead.getCollection();
    massert(13655700, "oplog collection not found", oplogColl);
    return oplogColl->uuid();
}

std::vector<OplogSlot> getNextOpTimes(OperationContext* opCtx,
                                      std::size_t count,
                                      std::size_t opTimeOffset) {
    return LocalOplogInfo::get(opCtx)->getNextOpTimes(opCtx, count, opTimeOffset);
}

// -------------------------------------

namespace {
NamespaceString extractNs(DatabaseName dbName, const BSONObj& cmdObj) {
    BSONElement first = cmdObj.firstElement();
    uassert(40073,
            str::stream() << "collection name has invalid type " << typeName(first.type()),
            first.canonicalType() == canonicalizeBSONType(BSONType::string));
    std::string_view coll = first.valueStringData();
    uassert(28635, "no collection name specified", !coll.empty());
    return NamespaceStringUtil::deserialize(dbName, coll);
}

NamespaceString extractNsFromUUID(OperationContext* opCtx, const UUID& uuid) {
    auto catalog = CollectionCatalog::get(opCtx);
    auto nss = catalog->lookupNSSByUUID(opCtx, uuid);
    uassert(ErrorCodes::NamespaceNotFound, "No namespace with UUID " + uuid.toString(), nss);
    return *nss;
}

NamespaceString extractNsFromUUIDorNs(OperationContext* opCtx,
                                      const NamespaceString& ns,
                                      const boost::optional<UUID>& ui,
                                      const BSONObj& cmd) {
    return ui ? extractNsFromUUID(opCtx, ui.value()) : extractNs(ns.dbName(), cmd);
}

BSONObj getObjWithSanitizedStorageEngineOptions(OperationContext* opCtx, const BSONObj& cmd) {
    static_assert(
        CreateCommand::kStorageEngineFieldName == IndexDescriptor::kStorageEngineFieldName,
        "Expected storage engine options field to be the same for collections and indexes.");

    if (auto storageEngineElem = cmd[IndexDescriptor::kStorageEngineFieldName]) {
        auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
        auto engineObj = storageEngineElem.embeddedObject();
        auto sanitizedObj =
            storageEngine->getSanitizedStorageOptionsForSecondaryReplication(engineObj);
        return cmd.addFields(BSON(IndexDescriptor::kStorageEngineFieldName << sanitizedObj));
    }
    return cmd;
}

/**
 * Returns whether to timestamp the write with the 'ts' field found in the operation. In general, we
 * do this for secondary oplog application, but there are some exceptions.
 */
bool shouldAssignTimestampForOplogApplication(OperationContext& opCtx,
                                              bool haveWrappingWriteUnitOfWork,
                                              OplogApplication::Mode mode) {
    if (opCtx.writesAreReplicated()) {
        // We do not assign timestamps on replicated writes since they will get their oplog
        // timestamp once they are logged. The operation may contain a timestamp if it is part
        // of a applyOps command, but we ignore it so that we don't violate oplog ordering.
        return false;
    } else if (haveWrappingWriteUnitOfWork) {
        // We do not assign timestamps to non-replicated writes that have a wrapping
        // WriteUnitOfWork, as they will get the timestamp on that WUOW. Use cases include:
        // Secondary oplog application of prepared transactions.
        return false;
    } else if (ReplicationCoordinator::get(&opCtx)->getSettings().isReplSet()) {
        // Secondary oplog application not in a WUOW uses the timestamp in the operation
        // document.
        return true;
    } else {
        // Only assign timestamps on standalones during replication recovery when
        // started with the 'recoverFromOplogAsStandalone' flag.
        return OplogApplication::inRecovering(mode);
    }
}

using OpApplyFn = std::function<Status(
    OperationContext* opCtx, const ApplierOperation& entry, OplogApplication::Mode mode)>;

struct ApplyOpMetadata {
    OpApplyFn applyFunc;
    // acceptableErrors are errors we accept for idempotency reasons.  Except for IndexNotFound,
    // they are only valid in non-steady-state oplog application modes.  IndexNotFound is always
    // allowed because index builds are not necessarily synchronized between secondary and primary.
    std::set<ErrorCodes::Error> acceptableErrors;
};

const StringMap<ApplyOpMetadata> kOpsMap = {
    {"create",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          const auto& entry = *op;
          const auto& ui = entry.getUuid();
          // Sanitize storage engine options to remove options which might not apply to this node.
          // See SERVER-68122.
          const auto cmd = getObjWithSanitizedStorageEngineOptions(opCtx, entry.getObject());
          const NamespaceString nss(extractNs(entry.getNss().dbName(), cmd));

          // Check the provider first: if the persistence provider requires replicated RecordIds
          // (e.g. DSC), allow the field regardless of FCV state. Only fall back to the feature
          // flag for clusters where the provider does not mandate it.
          // TODO SERVER-123600: Revisit FCV handling for recordIdsReplicated.
          const auto& ridsProvider =
              rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
          uassert(ErrorCodes::CommandNotSupported,
                  "'recordIdsReplicated' field may not be used for 'applyOps' without "
                  "featureFlagRecordIdsReplicated enabled",
                  mode != repl::OplogApplication::Mode::kApplyOpsCmd ||
                      !cmd["recordIdsReplicated"] || ridsProvider.shouldUseReplicatedRecordIds() ||
                      gFeatureFlagRecordIdsReplicated.isEnabled(
                          VersionContext::getDecoration(opCtx),
                          serverGlobalParams.featureCompatibility.acquireFCVSnapshot()));

          // Mode SECONDARY steady state replication should not allow create collection to rename an
          // existing collection out of the way. This leaves a collection orphaned and is a bug.
          // Renaming temporarily out of the way is only allowed for oplog replay, where we expect
          // any temporarily renamed aside collections to be sorted out by the time replay is
          // complete.
          const bool allowRenameOutOfTheWay = (mode != repl::OplogApplication::Mode::kSecondary);

          // Check whether there is an open but empty database where the name conflicts with the new
          // collection's database name. It is possible for a secondary's in-memory database state
          // to diverge from the primary's, if the primary rolls back the dropDatabase oplog entry
          // after closing its own in-memory database state. In this case, the primary may accept
          // creating a new database with a conflicting name to what the secondary still has open.
          // It is okay to simply close the empty database on the secondary in this case.
          if (auto duplicate =
                  DatabaseHolder::get(opCtx)->getNameWithConflictingCasing(nss.dbName())) {
              if (CollectionCatalog::get(opCtx)->getAllCollectionUUIDsFromDb(*duplicate).size() ==
                  0) {
                  fassert(7727801, dropDatabaseForApplyOps(opCtx, *duplicate).isOK());
              }
          }

          const boost::optional<CreateCollCatalogIdentifier> replicatedCatalogIdentifier =
              extractReplicatedCatalogIdentifier(opCtx, entry);

          Lock::DBLock dbLock(opCtx, nss.dbName(), MODE_IX, Date_t::max(), boost::none);

          // For applyOps commands if we don't see a recordIdReplicated field we let the node decide
          // the option depending if the fature flag is On. For all other create oplogs, the absence
          // of the field indicate it is a collection without recordIdsReplicated.
          boost::optional<bool> recordIdsReplicated =
              repl::OplogApplication::Mode::kApplyOpsCmd == mode ? boost::none
                                                                 : boost::optional<bool>(false);
          if (auto value = cmd["recordIdsReplicated"]; value.isBoolean()) {
              recordIdsReplicated = value.boolean();
          }

          if (auto idIndexElem = cmd["idIndex"]) {
              // Remove "idIndex" field from command.
              auto cmdWithoutIdIndex = cmd.removeField("idIndex");
              return createCollectionForApplyOps(opCtx,
                                                 nss.dbName(),
                                                 ui,
                                                 cmdWithoutIdIndex,
                                                 allowRenameOutOfTheWay,
                                                 idIndexElem.Obj(),
                                                 replicatedCatalogIdentifier,
                                                 recordIdsReplicated);
          }

          // Collections clustered by _id do not need _id indexes.
          if (auto clusteredElem = cmd["clusteredIndex"]) {
              return createCollectionForApplyOps(opCtx,
                                                 nss.dbName(),
                                                 ui,
                                                 cmd,
                                                 allowRenameOutOfTheWay,
                                                 boost::none,
                                                 replicatedCatalogIdentifier,
                                                 recordIdsReplicated);
          }

          // No _id index spec was provided, so we should build a v:1 _id index.
          BSONObjBuilder idIndexSpecBuilder;
          idIndexSpecBuilder.append(IndexDescriptor::kIndexVersionFieldName,
                                    static_cast<int>(IndexVersion::kV1));
          idIndexSpecBuilder.append(IndexDescriptor::kIndexNameFieldName,
                                    IndexConstants::kIdIndexName);
          idIndexSpecBuilder.append(IndexDescriptor::kKeyPatternFieldName, BSON("_id" << 1));
          return createCollectionForApplyOps(opCtx,
                                             nss.dbName(),
                                             ui,
                                             cmd,
                                             allowRenameOutOfTheWay,
                                             idIndexSpecBuilder.done(),
                                             replicatedCatalogIdentifier,
                                             recordIdsReplicated);
      },
      {ErrorCodes::NamespaceExists}}},
    {"createIndexes",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          // Sanitize storage engine options to remove options which might not apply to this node.
          // See SERVER-68122.
          const auto& entry = *op;
          const auto cmd = getObjWithSanitizedStorageEngineOptions(opCtx, entry.getObject());

          if (OplogApplication::Mode::kApplyOpsCmd == mode) {
              return {ErrorCodes::CommandNotSupported,
                      "The createIndexes operation is not supported in applyOps mode"};
          }

          const NamespaceString nss(
              extractNsFromUUIDorNs(opCtx, entry.getNss(), entry.getUuid(), cmd));
          BSONElement first = cmd.firstElement();
          invariant(first.fieldNameStringData() == "createIndexes");
          uassert(ErrorCodes::InvalidNamespace,
                  "createIndexes value must be a string",
                  first.type() == BSONType::string);
          BSONObj indexSpec = cmd.removeField("createIndexes");
          Lock::DBLock dbLock(opCtx, nss.dbName(), MODE_IX);
          Lock::CollectionLock collLock(opCtx, nss, MODE_X);
          createIndexForApplyOps(opCtx, indexSpec, entry.getObject2(), nss, mode);
          return Status::OK();
      },
      {ErrorCodes::IndexAlreadyExists,
       ErrorCodes::IndexBuildAlreadyInProgress,
       ErrorCodes::NamespaceNotFound}}},
    {"startIndexBuild",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          if (OplogApplication::Mode::kApplyOpsCmd == mode) {
              return {ErrorCodes::CommandNotSupported,
                      "The startIndexBuild operation is not supported in applyOps mode"};
          }

          const auto& entry = *op;
          const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
          auto swOplogEntry = IndexBuildOplogEntry::parse(
              opCtx, entry, shouldReplicateLocalCatalogIdentifiers(provider));
          if (!swOplogEntry.isOK()) {
              return swOplogEntry.getStatus().withContext(
                  "Error parsing 'startIndexBuild' oplog entry");
          }
          auto oplogEntry = std::move(swOplogEntry.getValue());

          // Sanitize storage engine options to remove options which might not apply to this node.
          // See SERVER-68122.
          auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
          const bool shouldGenerateInternalIdents =
              oplogEntry.indexBuildMethod == IndexBuildMethodEnum::kHybrid;
          for (auto& indexBuildInfo : oplogEntry.indexes) {
              indexBuildInfo.spec =
                  getObjWithSanitizedStorageEngineOptions(opCtx, indexBuildInfo.spec);
              if (indexBuildInfo.indexIdent.empty()) {
                  indexBuildInfo.indexIdent =
                      storageEngine->generateNewIndexIdent(entry.getNss().dbName());
              }
              if (shouldGenerateInternalIdents) {
                  indexBuildInfo.setInternalIdents(*storageEngine);
              }
          }

          if (index_builds::primary_driven::enabled(
                  opCtx, serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
              return index_builds::primary_driven::start(opCtx,
                                                         entry.getNss().dbName(),
                                                         oplogEntry.collUUID,
                                                         oplogEntry.buildUUID,
                                                         oplogEntry.indexes,
                                                         oplogEntry.indexBuildIdent);
          }

          IndexBuildsCoordinator::ApplicationMode applicationMode =
              IndexBuildsCoordinator::ApplicationMode::kNormal;
          if (mode == OplogApplication::Mode::kInitialSync) {
              applicationMode = IndexBuildsCoordinator::ApplicationMode::kInitialSync;
          }
          IndexBuildsCoordinator::get(opCtx)->applyStartIndexBuild(
              opCtx, applicationMode, oplogEntry);
          return Status::OK();
      },
      // These index related error codes needs to be ignored during initial sync because these
      // indexes can already be cloned during initial sync database cloning and the oplogs become
      // no-op. During steady state, since DDL oplogs are applied in serial, we should never see
      // these errors.
      {ErrorCodes::IndexAlreadyExists,
       ErrorCodes::IndexBuildAlreadyInProgress,
       ErrorCodes::IndexKeySpecsConflict,
       ErrorCodes::NamespaceNotFound}}},
    {"commitIndexBuild",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          if (OplogApplication::Mode::kApplyOpsCmd == mode) {
              return {ErrorCodes::CommandNotSupported,
                      "The commitIndexBuild operation is not supported in applyOps mode"};
          }

          const auto& entry = *op;
          const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
          auto swOplogEntry = IndexBuildOplogEntry::parse(
              opCtx, entry, shouldReplicateLocalCatalogIdentifiers(provider));
          if (!swOplogEntry.isOK()) {
              return swOplogEntry.getStatus().withContext(
                  "Error parsing 'commitIndexBuild' oplog entry");
          }
          auto oplogEntry = std::move(swOplogEntry.getValue());

          if (index_builds::primary_driven::enabled(
                  opCtx, serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
              return index_builds::primary_driven::commit(opCtx,
                                                          entry.getNss().dbName(),
                                                          oplogEntry.collUUID,
                                                          oplogEntry.buildUUID,
                                                          oplogEntry.indexes,
                                                          oplogEntry.multikey,
                                                          oplogEntry.indexBuildIdent);
          }

          auto* indexBuildsCoordinator = IndexBuildsCoordinator::get(opCtx);
          indexBuildsCoordinator->applyCommitIndexBuild(opCtx, oplogEntry);
          return Status::OK();
      },
      {ErrorCodes::IndexAlreadyExists,
       ErrorCodes::IndexBuildAlreadyInProgress,
       ErrorCodes::NamespaceNotFound,
       ErrorCodes::NoSuchKey}}},
    {"abortIndexBuild",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          if (OplogApplication::Mode::kApplyOpsCmd == mode) {
              return {ErrorCodes::CommandNotSupported,
                      "The abortIndexBuild operation is not supported in applyOps mode"};
          }

          const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
          auto swOplogEntry = IndexBuildOplogEntry::parse(
              opCtx, *op, shouldReplicateLocalCatalogIdentifiers(provider));
          if (!swOplogEntry.isOK()) {
              return swOplogEntry.getStatus().withContext(
                  "Error parsing 'abortIndexBuild' oplog entry");
          }
          auto oplogEntry = std::move(swOplogEntry.getValue());

          if (index_builds::primary_driven::enabled(
                  opCtx, serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
              return index_builds::primary_driven::abort(opCtx,
                                                         op->getNss().dbName(),
                                                         oplogEntry.collUUID,
                                                         oplogEntry.buildUUID,
                                                         oplogEntry.indexes,
                                                         oplogEntry.indexBuildIdent,
                                                         *oplogEntry.cause);
          }

          IndexBuildsCoordinator::get(opCtx)->applyAbortIndexBuild(opCtx, oplogEntry);
          return Status::OK();
      },
      {ErrorCodes::NamespaceNotFound}}},
    {"collMod",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          const auto& entry = *op;
          const auto cmd =
              backwards_compatible_collection_options::parseCollModCmdFromOplogEntry(entry);

          const auto tenantId = entry.getNss().tenantId();
          const auto vts = tenantId
              ? auth::ValidatedTenancyScopeFactory::create(
                    *tenantId, auth::ValidatedTenancyScopeFactory::TrustedForInnerOpMsgRequestTag{})
              : auth::ValidatedTenancyScope::kNotRequired;
          auto opMsg = OpMsgRequestBuilder::create(vts, entry.getNss().dbName(), cmd);
          auto collModCmd = CollMod::parse(
              opMsg.body,
              IDLParserContext(
                  "collModOplogEntry", vts, tenantId, SerializationContext::stateStorageRequest()));
          const auto nssOrUUID([&collModCmd, &entry, mode]() -> NamespaceStringOrUUID {
              // Oplog entries from secondary oplog application will allways have the Uuid set and
              // it is only invocations of applyOps directly that may omit it
              if (!entry.getUuid()) {
                  invariant(mode == OplogApplication::Mode::kApplyOpsCmd);
                  return collModCmd.getNamespace();
              }

              return {collModCmd.getDbName(), *entry.getUuid()};
          }());
          return processCollModCommandForApplyOps(opCtx, nssOrUUID, collModCmd, mode);
      },
      {ErrorCodes::IndexNotFound, ErrorCodes::NamespaceNotFound}}},
    {"dbCheck",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status { return dbCheckOplogCommand(opCtx, *op, mode); },
      {}}},
    {"dropDatabase",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status { return dropDatabaseForApplyOps(opCtx, op->getNss().dbName()); },
      {ErrorCodes::NamespaceNotFound}}},
    {"drop",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          const auto& entry = *op;
          const auto& cmd = entry.getObject();
          auto nss = extractNsFromUUIDorNs(opCtx, entry.getNss(), entry.getUuid(), cmd);
          // Parse optime from oplog entry unless we are applying this command in standalone or on a
          // primary (replicated writes enabled).
          OpTime opTime;
          if (!opCtx->writesAreReplicated()) {
              opTime = entry.getOpTime();
          }
          return dropCollectionForApplyOps(
              opCtx, nss, opTime, DropCollectionSystemCollectionMode::kAllowSystemCollectionDrops);
      },
      {ErrorCodes::NamespaceNotFound}}},
    {"dropIndexes",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          const auto& entry = *op;
          const auto& cmd = entry.getObject();
          return dropIndexesForApplyOps(
              opCtx, extractNsFromUUIDorNs(opCtx, entry.getNss(), entry.getUuid(), cmd), cmd);
      },
      {ErrorCodes::NamespaceNotFound, ErrorCodes::IndexNotFound}}},
    {"renameCollection",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          // Parse optime from oplog entry unless we are applying this command in standalone or on a
          // primary (replicated writes enabled).
          OpTime opTime;
          const auto& entry = *op;
          if (!opCtx->writesAreReplicated()) {
              opTime = entry.getOpTime();
          }

          // renameCollectionForApplyOps assumes that the operation is being applied exclusively,
          // with no concurrent writers. This holds because this function is only called either from
          // - The applyOps command, which acquires the global lock in MODE_X, or
          // - Oplog application, which processes DDLs like rename individually, in their own batch.
          tassert(
              10374401,
              "expected either an exclusive global lock, or to be applying the rename exclusively",
              mode != repl::OplogApplication::Mode::kApplyOpsCmd ||
                  shard_role_details::getLocker(opCtx)->isW());

          return renameCollectionForApplyOps(
              opCtx, entry.getUuid(), entry.getTid(), entry.getObject(), opTime);
      },
      {ErrorCodes::NamespaceNotFound, ErrorCodes::NamespaceExists}}},
    {"importCollection",
     {[](OperationContext*, const ApplierOperation& op, OplogApplication::Mode) -> Status {
         const auto& entry = *op;
         LOGV2_ERROR(11921200,
                     "Ignoring importCollection oplog entry",
                     "opTime"_attr = entry.getOpTime(),
                     "entry"_attr = redact(entry.toBSONForLogging()));
         return Status::OK();
     }}},
    {"applyOps",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         return op->shouldPrepare() ? applyPrepareTransaction(opCtx, op, mode)
                                    : applyApplyOpsOplogEntry(opCtx, *op, mode);
     }}},
    {"commitTransaction",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         return applyCommitTransaction(opCtx, op, mode);
     }}},
    {"abortTransaction",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         return applyAbortTransaction(opCtx, op, mode);
     }}},
    {"createDatabaseMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onCreateDatabaseMetadata(opCtx, *op);
         return Status::OK();
     }}},
    {"dropDatabaseMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onDropDatabaseMetadata(opCtx, *op);
         return Status::OK();
     }}},
    {"invalidateAllCollectionMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onInvalidateAllCollectionMetadata(opCtx, *op);
         return Status::OK();
     }}},
    {"invalidateAllDatabaseMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onInvalidateAllDatabaseMetadata(opCtx, *op);
         return Status::OK();
     }}},
    {"invalidateCollectionMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onInvalidateCollectionMetadata(opCtx, *op);
         return Status::OK();
     }}},
    {"setAllowChunkOperations",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onSetAllowChunkOperations(opCtx, *op);
         return Status::OK();
     }}},
    {"updateCollectionMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
         opCtx->getServiceContext()->getOpObserver()->onUpdateCollectionMetadata(opCtx, *op);
         return Status::OK();
     }}},
    {"truncateRange",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          const auto& entry = *op;
          const auto& cmd = entry.getObject();
          // for truncateRange, the full namespace including database name is in the
          // first command element, rather than just the usual ns value without database name.
          auto ns = NamespaceStringUtil::deserialize(boost::none,
                                                     cmd.firstElement().valueStringData(),
                                                     SerializationContext::stateDefault());

          const auto truncateRangeEntry = TruncateRangeOplogEntry::parse(cmd);

          // Time spent on a failed apply is still included.
          Timer timer;
          bool applied = false;
          ScopeGuard recordStatsGuard([&] {
              if (ns.isOplog()) {
                  oplog_truncation::recordAppliedTruncationStats(Microseconds(timer.micros()),
                                                                 applied ? 1 : 0);
              }
          });
          writeConflictRetryWithLimit(opCtx, "applyOps_truncateRange", ns, [&] {
              const auto coll =
                  acquireCollection(opCtx,
                                    CollectionAcquisitionRequest(
                                        ns,
                                        PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                        repl::ReadConcernArgs::get(opCtx),
                                        AcquisitionPrerequisites::kWrite),
                                    MODE_IX);
              uassert(ErrorCodes::NamespaceNotFound,
                      str::stream() << "Failed to truncate due to missing collection: "
                                    << ns.toStringForErrorMsg(),
                      coll.exists());

              // During recovery, replication frontiers (lastAppliedOpTime / allDurableTimestamp)
              // are not yet fully initialized, so the RecordId range validation inside
              // truncateRange would incorrectly reject valid ranges. The oplog entry itself is the
              // authoritative source of truth here.
              const bool shouldValidateRecordIdRange = !OplogApplication::inRecovering(mode);

              WriteUnitOfWork wuow(opCtx);
              collection_internal::truncateRange(opCtx,
                                                 coll.getCollectionPtr(),
                                                 truncateRangeEntry.getMinRecordId(),
                                                 truncateRangeEntry.getMaxRecordId(),
                                                 truncateRangeEntry.getBytesDeleted(),
                                                 truncateRangeEntry.getDocsDeleted(),
                                                 shouldValidateRecordIdRange);
              wuow.commit();
          });
          applied = true;
          return Status::OK();
      },
      {ErrorCodes::NamespaceNotFound}}},
    // TODO(SERVER-114573): Remove once 9.0 becomes last-lts, as this oplog entry won't be
    // supported anymore.
    {"upgradeDowngradeViewlessTimeseries",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          // Do not apply this oplog entry in initial sync mode, where it may be applied on
          // a state where system.views and _mdb_catalog were cloned at different points in time.
          // (Initial sync is incompatible with FCV changes, so we don't need to support this case.)
          if (mode == OplogApplication::Mode::kInitialSync) {
              return Status(ErrorCodes::OplogOperationUnsupported,
                            str::stream() << "Applying viewless timeseries upgrade/downgrade not "
                                             "supported in initial sync: "
                                          << redact(op->toBSONForLogging()));
          }

          const auto& entry = *op;
          auto cmd = UpgradeDowngradeViewlessTimeseriesOplogEntry::parse(entry.getObject());

          auto ns = NamespaceStringUtil::deserialize(entry.getNss().dbName(),
                                                     cmd.getUpgradeDowngradeViewlessTimeseries());

          tassert(11450502,
                  "upgradeDowngradeViewlessTimeseries oplog entries must have an UUID",
                  entry.getUuid().has_value());

          if (cmd.getIsUpgrade()) {
              timeseries::upgradeToViewlessTimeseries(opCtx, ns, entry.getUuid());
          } else {
              // Use skipViewCreation from oplog entry if present, otherwise default to false.
              const bool skipViewCreation = cmd.getSkipViewCreation().value_or(false);
              timeseries::downgradeFromViewlessTimeseries(
                  opCtx, ns, entry.getUuid(), skipViewCreation);
          }

          return Status::OK();
      },
      {ErrorCodes::NamespaceNotFound}}},
    {"setMultikeyMetadata",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          const auto& entry = *op;
          const auto& cmd = entry.getObject();
          const auto& ns = NamespaceStringUtil::deserialize(boost::none,
                                                            cmd.firstElement().valueStringData(),
                                                            SerializationContext::stateDefault());

          const auto setMkEntry = SetMultikeyMetadataOplogEntry::parse(cmd);
          const auto idxName = setMkEntry.getIdxName();
          const auto pathsObj = setMkEntry.getPaths();

          // Ignore setMultikeyMetadata when in initial sync, to avoid having to deal with
          // idempotency. This is acceptable because by design, the resynced node is not expected to
          // have consistent multikey timestamping relative to its sync source. The syncing node
          // will apply the multikey metadata implicitly during cloning and/or oplog application.
          // See SERVER-113190.
          if (mode == OplogApplication::Mode::kInitialSync) {
              LOGV2_DEBUG(11643500,
                          1,
                          "Skipping applying operation during initialSync",
                          "oplogEntry"_attr = redact(op->toBSONForLogging()));
              return Status::OK();
          }

          writeConflictRetryWithLimit(opCtx, "applyOps_setMultikeyMetadata", ns, [&] {
              const auto coll = acquireCollection(
                  opCtx,
                  CollectionAcquisitionRequest(ns,
                                               PlacementConcern::kPretendUnsharded,
                                               repl::ReadConcernArgs::get(opCtx),
                                               AcquisitionPrerequisites::kWrite),
                  MODE_IX);
              uassert(ErrorCodes::NamespaceNotFound,
                      str::stream() << "Failed to set multikey paths due to missing collection: "
                                    << ns.toStringForErrorMsg(),
                      coll.exists());

              const auto idxEntry =
                  coll.getCollectionPtr()->getIndexCatalog()->findIndexByName(opCtx, idxName);
              uassert(ErrorCodes::IndexNotFound,
                      str::stream()
                          << "Failed to set multikey paths due to missing index: " << idxName,
                      idxEntry);

              // Determine if this is a wildcard index from the catalog, then either regenerate
              // wildcard metadata KeyStrings or parse regular multikey paths.
              const bool isWildcard =
                  idxEntry->descriptor()->getAccessMethodName() == IndexNames::WILDCARD;

              KeyStringSet metadataKeys;
              MultikeyPaths multikeyPaths;
              if (isWildcard) {
                  const auto* sdi =
                      idxEntry->accessMethod()->asSortedData()->getSortedDataInterface();
                  metadataKeys =
                      set_multikey_metadata_oplog_helpers::regenerateMetadataKeysFromFieldPaths(
                          pathsObj,
                          sdi->getKeyStringVersion(),
                          sdi->getOrdering(),
                          sdi->rsKeyFormat(),
                          idxEntry->descriptor()->keyPattern());
              } else {
                  multikeyPaths = uassertStatusOK(multikey_paths::parse(pathsObj));
              }

              WriteUnitOfWork wuow(opCtx);
              idxEntry->setMultikeyForApplyOps(
                  opCtx, coll.getCollectionPtr(), metadataKeys, multikeyPaths);
              wuow.commit();
          });
          return Status::OK();
      },
      {}}},
    {
        "dropIdent",
        {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
             -> Status {
             const auto& ident = op->getObject().firstElement().valueStringData();
             const Timestamp& dropIdentTs = op->getTimestamp();

             opCtx->getServiceContext()->getStorageEngine()->dropIdentTimestamped(
                 opCtx, ident, dropIdentTs);
             return Status::OK();
         },
         {}},
    },
    {"initReplicatedFastCount",
     {[](OperationContext* opCtx, const ApplierOperation& op, OplogApplication::Mode mode)
          -> Status {
          if (!op->getObject2()) {
              return Status(ErrorCodes::BadValue,
                            "initReplicatedFastCount oplog entry missing o2 field");
          }
          const auto parsedO2 = InitReplicatedFastCountO2::parse(*op->getObject2());

          if (parsedO2.getFastCountMetadataStoreIdent() != ident::kFastCountMetadataStore) {
              return Status(ErrorCodes::BadValue,
                            fmt::format("Invalid fast count metadata ident: {} (expected {})",
                                        parsedO2.getFastCountMetadataStoreIdent(),
                                        ident::kFastCountMetadataStore));
          }
          if (parsedO2.getFastCountMetadataStoreTimestampsIdent() !=
              ident::kFastCountMetadataStoreTimestamps) {
              return Status(ErrorCodes::BadValue,
                            fmt::format("Invalid fast count timestamps ident: {} (expected {})",
                                        parsedO2.getFastCountMetadataStoreTimestampsIdent(),
                                        ident::kFastCountMetadataStoreTimestamps));
          }

          // KeyFormats are not validated in the RecordStore create path, and
          // ReplicatedFastCountManager requires a StringKeyedContainer for metadata and an
          // IntegerKeyedContainer for timestamps. Validate them here before attempting creation.
          auto validateKeyFormat =
              [](std::string_view ident, int keyFormatInt, KeyFormat expected) -> Status {
              if (keyFormatInt != static_cast<int>(expected)) {
                  return Status(
                      ErrorCodes::BadValue,
                      fmt::format("Invalid keyFormat value: {} for ident: {} (expected {})",
                                  keyFormatInt,
                                  ident,
                                  static_cast<int>(expected)));
              }
              return Status::OK();
          };

          if (auto status = validateKeyFormat(parsedO2.getFastCountMetadataStoreIdent(),
                                              parsedO2.getFastCountMetadataStoreKeyFormat(),
                                              KeyFormat::String);
              !status.isOK()) {
              return status;
          }
          constexpr KeyFormat metadataKeyFormat = KeyFormat::String;

          if (auto status =
                  validateKeyFormat(parsedO2.getFastCountMetadataStoreTimestampsIdent(),
                                    parsedO2.getFastCountMetadataStoreTimestampsKeyFormat(),
                                    KeyFormat::Long);
              !status.isOK()) {
              return status;
          }
          constexpr KeyFormat timestampsKeyFormat = KeyFormat::Long;

          auto status =
              createInternalFastCountContainers(opCtx,
                                                op->getNss(),
                                                parsedO2.getFastCountMetadataStoreIdent(),
                                                metadataKeyFormat,
                                                parsedO2.getFastCountMetadataStoreTimestampsIdent(),
                                                timestampsKeyFormat,
                                                /*writeToOplog=*/false);

          // TODO SERVER-114575 Is this check still necessary if layered table drops can't leave
          // dangling idents.
          if (status == ErrorCodes::ObjectAlreadyExists) {
              if (auto [metadataStatus, _] =
                      handleExistingFastCountIdent(opCtx,
                                                   op->getNss(),
                                                   parsedO2.getFastCountMetadataStoreIdent(),
                                                   metadataKeyFormat);
                  !metadataStatus.isOK()) {
                  return metadataStatus;
              }
              if (auto [timestampsStatus, _] = handleExistingFastCountIdent(
                      opCtx,
                      op->getNss(),
                      parsedO2.getFastCountMetadataStoreTimestampsIdent(),
                      timestampsKeyFormat);
                  !timestampsStatus.isOK()) {
                  return timestampsStatus;
              }

              LOGV2(12309401,
                    "Both replicated fast count idents still exist on disk after drop attempts. "
                    "They can both be re-used");
          } else if (!status.isOK()) {
              return status;
          }

          auto& manager =
              replicated_fast_count::ReplicatedFastCountManager::get(opCtx->getServiceContext());
          manager.initializeContainerStores(opCtx);
          shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();

          return Status::OK();
      },
      {}}}};

// Writes a change stream pre-image 'preImage' associated with oplog entry 'oplogEntry' and a write
// operation to collection 'collection'.
void writeChangeStreamPreImage(OperationContext* opCtx,
                               const CollectionPtr& collection,
                               const mongo::repl::OplogEntry& oplogEntry,
                               const BSONObj& preImage) {
    Timestamp timestamp = oplogEntry.getTimestampForPreImage();
    int64_t applyOpsIndex = oplogEntry.getApplyOpsIndex();

    ChangeStreamPreImageId preImageId{collection->uuid(), timestamp, applyOpsIndex};
    ChangeStreamPreImage preImageDocument{
        std::move(preImageId), oplogEntry.getWallClockTimeForPreImage(), preImage};

    ChangeStreamPreImagesCollectionManager::get(opCtx).insertPreImage(opCtx, preImageDocument);
}

// Throws with the error message including the information of the oplog entry, the document found by
// the _id field, and its record id.
void assertOnInconsistentDocuments(OperationContext* opCtx,
                                   const CollectionPtr& coll,
                                   const BSONObj& oplogEntry,
                                   const OplogEntry& op,
                                   const BSONElement& idField,
                                   uint64_t msgId,
                                   const std::string& reason) {
    BSONObj docById;
    auto rid = Helpers::findById(opCtx, coll, idField.wrap());
    if (!rid.isNull()) {
        Snapshotted<BSONObj> snap;
        if (coll->findDoc(opCtx, rid, &snap)) {
            docById = snap.value();
        }
    }

    uasserted(msgId,
              fmt::format("While applying an oplog entry: '{}' during steady state replication "
                          "with timestamp: '{}' and term: '{}' to a replicated record id "
                          "collection, {}. Existing document with _id: '{}' has recordId: '{}'",
                          oplogEntry.toString(),
                          op.getTimestamp().toString(),
                          op.getTerm().has_value() ? op.getTerm().value() : -1,
                          reason,
                          !docById.isEmpty() ? redact(docById).toString() : "Not found",
                          rid.toString()));
}

/**
 * Returns true if 'nss' is one of the internal collections that resharding materializes through
 * at-least-once oplog application: the temporary output collection or a per-donor conflict stash
 * collection. While being built these collections can transiently hold invalid BSON that the
 * recipient commits without validating (for example time-series buckets carrying stale $v:2 diffs)
 * and that self-heals before the collection is finalized. See SERVER-130723 / SERVER-130080.
 */
bool isReshardingInternalCollection(const NamespaceString& nss) {
    return nss.isTemporaryReshardingCollection() || nss.isReshardingConflictStashCollection();
}

// Extracts the per-document hash 'h' carried on an oplog entry, if present.
boost::optional<CollectionHash> getValidationHash(const OplogEntry& op) {
    const auto& sizeMeta = op.getDurableReplOperation().getSizeMetadata();
    if (!sizeMeta) {
        return boost::none;
    }
    const SingleOpSizeMetadata* singleOpMeta = std::get_if<SingleOpSizeMetadata>(&sizeMeta.value());
    if (!singleOpMeta) {
        return boost::none;
    }
    return singleOpMeta->getH();
}

// Renders one of the images a validation hash was taken over for logging. The pre-image of an
// insert and the post-image of a delete do not exist, so there is nothing to render for them.
std::string renderValidationHashImage(boost::optional<const BSONObj&> image) {
    return image ? redact(*image).toString() : std::string("<not applicable>");
}

// Hashes one of the images a validation hash was taken over, where there is such an image.
boost::optional<CollectionHash> hashValidationHashImage(boost::optional<const BSONObj&> image) {
    return image ? boost::make_optional(computeDocValidationHash(*image)) : boost::none;
}

// A clustered collection's record id is derived from its document rather than carried on the oplog
// entry, so the insert appliers have no record id to hand to verifyValidationHash().
RecordId resolveRecordIdForDiagnostics(const CollectionPtr& collection,
                                       const RecordId& recordId,
                                       const BSONObj& doc) {
    if (!recordId.isNull() || !clustered_util::isClusteredOnId(collection->getClusteredInfo())) {
        return recordId;
    }
    auto swRecordId = record_id_helpers::keyForDoc(
        doc, collection->getClusteredInfo()->getIndexSpec(), collection->getDefaultCollator());
    return swRecordId.isOK() ? swRecordId.getValue() : RecordId();
}

// Compares 'actualHash', recomputed by this non-primary over 'preImage' and 'postImage', against
// the hash the primary recorded on 'op'. Every mismatch is logged. It is then fatal, unless
// 'continuousInternodeValidationFatalOnMismatch' is disabled or the node is still starting up.
// 'actualHash' is none when this node cannot recompute the hash, which is reported as a mismatch.
//
// An update hashes both of its images and XOR-es the two together, so it passes both. An insert
// hashes only the document it inserts and a delete only the document it removes, so those pass that
// one image and nothing for the side they do not have.
//
// A mismatch is reported with both images and with each one's hash, which is only rehashed on that
// path. The hash an update carries is a XOR, so the composite alone cannot show which of the two
// images this node disagrees with, and the images themselves are what an investigation has to
// compare against a node that did not diverge.
//
// A mismatch that reproduces from the last checkpoint would otherwise be hit again on every
// restart. Making it fatal during startup turns it into a crash loop that no restart can clear,
// and with the primary down that leaves the set hard down with no node able to complete startup
// and take over. Startup therefore logs and continues, accepting that the node may serve or make
// durable the diverged data, and keeps the fatal behaviour for mismatches seen once the node is
// past startup and the set has a healthy source of truth to fall back on. Mismatches are also
// non-fatal while the node is on its initial startup storage checkpoint.
void verifyValidationHash(OperationContext* opCtx,
                          const CollectionPtr& collection,
                          const RecordId& recordId,
                          boost::optional<const BSONObj&> preImage,
                          boost::optional<const BSONObj&> postImage,
                          boost::optional<CollectionHash> actualHash,
                          const OplogEntry& op) {
    const boost::optional<CollectionHash> expectedHash = getValidationHash(op);
    invariant(expectedHash);
    if (MONGO_unlikely(skewStandbyDocumentValidationHash.shouldFail()) && actualHash) {
        *actualHash ^= CollectionHash{1};
    }
    if (actualHash && *expectedHash == *actualHash) {
        return;
    }

    // Count the divergence before gathering diagnostics. The counter is only observable on the
    // paths that continue below: when this node aborts it does so before the counter is ever
    // exported.
    incrementDocumentHashMismatchCount(op.getOpType());

    // Read back the document we just persisted to compare against what this node actually stored.
    // The record id and the diff are derived from the pre-image wherever there is one, and from the
    // inserted document otherwise.
    invariant(preImage || postImage);
    const auto diagnosticDoc = preImage ? *preImage : *postImage;
    const RecordId resolvedRecordId =
        resolveRecordIdForDiagnostics(collection, recordId, diagnosticDoc);
    Snapshotted<BSONObj> readBack;
    const bool foundStoredDocument =
        !resolvedRecordId.isNull() && collection->findDoc(opCtx, resolvedRecordId, &readBack);
    const BSONObj storedDocument = foundStoredDocument ? readBack.value().getOwned() : BSONObj();
    // For deletes the document has not been removed yet, so 'diagnosticDoc' is the stored document
    // and a diff would always be empty. With no stored document there is nothing to diff against,
    // and an all-fields-deleted diff would read as though this node held nothing. Without an actual
    // hash this node had no pre-image, so the stored document is the one it just wrote and a diff
    // would read as though the images agreed.
    boost::optional<BSONObj> fieldLevelDiff =
        (op.getOpType() == OpTypeEnum::kDelete || !foundStoredDocument || !actualHash)
        ? boost::none
        : doc_diff::computeInlineDiff(diagnosticDoc, storedDocument);

    auto replCoord = repl::ReplicationCoordinator::get(opCtx);
    const HostAndPort nodeId = replCoord->getMyHostAndPort();
    const MemberState memberState = replCoord->getMemberState();

    const bool inStartup =
        memberState.startup() || memberState.startup2() || isOnFirstStorageCheckpoint(opCtx);
    const bool isFatal = continuousInternodeValidationFatalOnMismatch.load() && !inStartup;

    // Reported the same way whether this node is about to abort or about to carry on, so that a
    // mismatch is found by the same search either way.
    LOGV2_ERROR(12882800,
                "Document validation hash mismatch",
                "expectedHash"_attr = *expectedHash,
                "actualHash"_attr = actualHash,
                "preImageHash"_attr = hashValidationHashImage(preImage),
                "postImageHash"_attr = hashValidationHashImage(postImage),
                "preImage"_attr = renderValidationHashImage(preImage),
                "postImage"_attr = renderValidationHashImage(postImage),
                logAttrs(op.getNss()),
                "id"_attr = redact(op.getIdElement().wrap()),
                "recordId"_attr = resolvedRecordId,
                "timestamp"_attr = op.getTimestamp().toString(),
                "opType"_attr = idl::serialize(op.getOpType()),
                "nodeId"_attr = nodeId,
                "oplogEntry"_attr = redact(op.toBSONForLogging()),
                "storedDocument"_attr = (foundStoredDocument ? redact(storedDocument).toString()
                                                             : std::string("<not found>")),
                "fieldLevelDiff"_attr = (fieldLevelDiff ? redact(*fieldLevelDiff).toString()
                                                        : std::string("<not derivable>")));

    // The mismatch and its diagnostics are reported above, on either path. What follows only
    // records which of the two outcomes was taken, so it repeats nothing from that line.
    if (inStartup) {
        LOGV2_ERROR(13445800,
                    "Continuing startup after a document validation hash mismatch. This node may "
                    "serve or make durable data that has not passed validation",
                    "memberState"_attr = memberState.toString());
    }

    if (isFatal) {
        LOGV2_FATAL(12851600, "Aborting after a document validation hash mismatch");
    }
}

// Everything shouldVerifyValidationHash() requires except the presence of a hash on the individual
// entry. Split out because it depends only on the collection and the application mode, so a grouped
// insert can evaluate it once for the whole batch and then check only the per-entry hash.
bool isValidationHashVerifiableFor(OperationContext* opCtx,
                                   const CollectionPtr& collection,
                                   OplogApplication::Mode mode) {
    if (mode != OplogApplication::Mode::kSecondary) {
        return false;
    }
    // Emergency override that only skips hash verification.
    if (MONGO_unlikely(disableContinuousInternodeValidation.load())) {
        return false;
    }
    if (!isCollectionHashEligible(collection)) {
        return false;
    }
    if (!isContinuousInternodeValidationPerDocumentEnabled(opCtx)) {
        return false;
    }
    // Resharding's collections may carry a hash, but are materialized at-least-once and commit
    // transiently invalid documents that self-heal, so they are not verified.
    return !isReshardingInternalCollection(collection->ns());
}

// Hashes this node's own image of 'op' wherever the primary recorded a hash on it. The checkpoint
// validator records this hash rather than the primary's.
template <typename ComputeHash>
boost::optional<CollectionHash> computeLocalValidationHash(OplogApplication::Mode mode,
                                                           const OplogEntry& op,
                                                           ComputeHash&& computeHash) {
    if (mode != OplogApplication::Mode::kSecondary || !getValidationHash(op)) {
        return boost::none;
    }
    // Resharding's collections are not verified, so this node carries the primary's hash instead of
    // hashing its own copy. That keeps the collection's hash present once it is renamed onto the
    // source namespace, where this node's own hashes are compared again.
    // TODO(SERVER-138102): Determine whether this node can hash its own copy of resharding's
    // collections.
    if (isReshardingInternalCollection(op.getNss())) {
        return getValidationHash(op);
    }
    return computeHash();
}
}  // namespace

bool shouldVerifyValidationHash(OperationContext* opCtx,
                                const CollectionPtr& collection,
                                OplogApplication::Mode mode,
                                const OplogEntry& op) {
    return getValidationHash(op).has_value() &&
        isValidationHashVerifiableFor(opCtx, collection, mode);
}

constexpr std::string_view OplogApplication::kInitialSyncOplogApplicationMode;
constexpr std::string_view OplogApplication::kRecoveringOplogApplicationMode;
constexpr std::string_view OplogApplication::kStableRecoveringOplogApplicationMode;
constexpr std::string_view OplogApplication::kUnstableRecoveringOplogApplicationMode;
constexpr std::string_view OplogApplication::kSecondaryOplogApplicationMode;
constexpr std::string_view OplogApplication::kApplyOpsCmdOplogApplicationMode;

std::string_view OplogApplication::modeToString(OplogApplication::Mode mode) {
    switch (mode) {
        case OplogApplication::Mode::kInitialSync:
            return OplogApplication::kInitialSyncOplogApplicationMode;
        case OplogApplication::Mode::kUnstableRecovering:
            return OplogApplication::kUnstableRecoveringOplogApplicationMode;
        case OplogApplication::Mode::kStableRecovering:
            return OplogApplication::kStableRecoveringOplogApplicationMode;
        case OplogApplication::Mode::kSecondary:
            return OplogApplication::kSecondaryOplogApplicationMode;
        case OplogApplication::Mode::kApplyOpsCmd:
            return OplogApplication::kApplyOpsCmdOplogApplicationMode;
    }
    MONGO_UNREACHABLE;
}

StatusWith<OplogApplication::Mode> OplogApplication::parseMode(const std::string& mode) {
    if (mode == OplogApplication::kInitialSyncOplogApplicationMode) {
        return OplogApplication::Mode::kInitialSync;
    } else if (mode == OplogApplication::kRecoveringOplogApplicationMode) {
        // This only being used in applyOps command which is controlled by the client, so it should
        // be unstable.
        return OplogApplication::Mode::kUnstableRecovering;
    } else if (mode == OplogApplication::kSecondaryOplogApplicationMode) {
        return OplogApplication::Mode::kSecondary;
    } else if (mode == OplogApplication::kApplyOpsCmdOplogApplicationMode) {
        return OplogApplication::Mode::kApplyOpsCmd;
    } else {
        return Status(ErrorCodes::FailedToParse,
                      str::stream() << "Invalid oplog application mode provided: " << mode);
    }
    MONGO_UNREACHABLE;
}

void OplogApplication::checkOnOplogFailureForRecovery(OperationContext* opCtx,
                                                      const mongo::NamespaceString& nss,
                                                      const mongo::BSONObj& oplogEntry,
                                                      const OpTime& opTime,
                                                      const std::string& errorMsg) {
    const bool isReplicaSet =
        repl::ReplicationCoordinator::get(opCtx->getServiceContext())->getSettings().isReplSet();
    // Relax the constraints of oplog application if the node is not a replica set member or the
    // node is in the middle of a selective restore (in this case, applying oplog entries for
    // selectively unrestored collections will result in NamespaceNotFound errors that should be
    // ignored.)
    if (!isReplicaSet || storageGlobalParams.restore) {
        LOGV2_DEBUG(9452700,
                    1,
                    "Skipped processing an error during oplog application.",
                    "opTime"_attr = opTime,
                    "oplogEntry"_attr = redact(oplogEntry),
                    "error"_attr = errorMsg);
        return;
    }

    // During the recovery process, certain configuration collections such as
    // 'config.image_collections' are handled differently, which may result in encountering oplog
    // application failures in common scenarios, and therefore assert statements are not used.
    if (nss.isConfigDB()) {
        LOGV2_DEBUG(
            5415002,
            1,
            "Error applying operation while recovering from stable checkpoint. This is related to "
            "one of the configuration collections so this error might be benign.",
            "opTime"_attr = opTime,
            "oplogEntry"_attr = redact(oplogEntry),
            "error"_attr = errorMsg);
    } else if (getTestCommandsEnabled()) {
        // Only fassert in test environment.
        LOGV2_FATAL(5415000,
                    "Error applying operation while recovering from stable "
                    "checkpoint. This can lead to data corruption.",
                    "opTime"_attr = opTime,
                    "oplogEntry"_attr = redact(oplogEntry),
                    "error"_attr = errorMsg);
    } else {
        LOGV2_WARNING(5415001,
                      "Error applying operation while recovering from stable "
                      "checkpoint. This can lead to data corruption.",
                      "opTime"_attr = opTime,
                      "oplogEntry"_attr = redact(oplogEntry),
                      "error"_attr = errorMsg);
    }
}

NamespaceString OplogApplication::extractNsFromCmd(DatabaseName dbName, const BSONObj& cmdObj) {
    return extractNs(dbName, cmdObj);
}


// Logger for oplog constraint violations.
OplogConstraintViolationLogger* oplogConstraintViolationLogger;

MONGO_INITIALIZER(CreateOplogConstraintViolationLogger)(InitializerContext* context) {
    oplogConstraintViolationLogger = new OplogConstraintViolationLogger();
}

void logOplogConstraintViolation(OperationContext* opCtx,
                                 const NamespaceString& nss,
                                 OplogConstraintViolationEnum type,
                                 const std::string& operation,
                                 const BSONObj& opObj,
                                 boost::optional<Status> status,
                                 bool isCappedCollection,
                                 bool cappedViolationIsTolerated) {
    // Log the violation to initialized OplogConstraintViolationLogger
    oplogConstraintViolationLogger->logViolationIfReady(
        type, opObj, status, isCappedCollection, cappedViolationIsTolerated);
}

void resetOplogConstraintViolationLoggerForTest() {
    oplogConstraintViolationLogger->resetForTest();
}

namespace {
// The result of an update that did not match a document.
UpdateResult noMatchUpdateResult() {
    return {/*existing=*/false,
            /*modifiers=*/false,
            /*numDocsModified=*/0ULL,
            /*numMatched=*/0ULL,
            /*upsertedObject=*/BSONObj::kEmptyObject};
}

// Applies an update whose document does not exist at 'rid' on a steady state secondary as an
// upsert, inserting the document the update produces at 'rid'. The validation metadata on an update
// entry describes a change from the primary's pre-image, which this node does not have, so it is
// treated as failing validation, with the severity its validation is configured with. The caller
// has already reported the missing document.
UpdateResult upsertByRid(OperationContext* opCtx,
                         const RecordId& rid,
                         const OplogEntry& op,
                         const CollectionAcquisition& coll,
                         const BSONElement& idField,
                         const UpdateRequest& request) {
    const CollectionPtr& collPtr = coll.getCollectionPtr();

    // The size delta is per-collection replicated metadata, so failing to verify it is only fatal
    // when per-collection validation failures are. Otherwise no delta is recorded for the
    // checkpoint validator, as on the query path.
    const auto& sizeMeta = op.getDurableReplOperation().getSizeMetadata();
    const auto* singleOpMeta =
        sizeMeta ? std::get_if<SingleOpSizeMetadata>(&sizeMeta.value()) : nullptr;
    if (singleOpMeta && singleOpMeta->getSz()) {
        logOplogConstraintViolation(opCtx,
                                    op.getNss(),
                                    OplogConstraintViolationEnum::kReplicatedSizeDeltaMismatch,
                                    "update",
                                    redact(op.toBSONForLogging()),
                                    /*status=*/boost::none);
        uassert(11869501,
                fmt::format("Cannot verify the replicated size delta of an update applied as an "
                            "upsert for ns: '{}', uuid: '{}', rid: '{}', oplog sz: '{}', "
                            "opTime: '{}', oplog entry: '{}'",
                            collPtr->ns().toStringForErrorMsg(),
                            collPtr->uuid().toString(),
                            rid.toString(),
                            *singleOpMeta->getSz(),
                            op.getOpTime().toString(),
                            redact(op.toBSONForLogging()).toString()),
                !fassertOnPerCollectionContinuousInternodeValidationFailure.load());
    }

    const BSONObj newDoc = update::produceOplogUpsertDocument(opCtx, coll, request);

    InsertStatement insertStmt(newDoc);
    // Insert at the RecordId from the oplog entry, or the document would get a locally allocated
    // one. For clustered collections, the document's rid is derived from _id, and the insert path
    // uses the document to derive it so we do not need to set it here.
    if (op.getDurableReplOperation().getRecordId()) {
        insertStmt.replicatedRecordId = rid;
    }
    const Status status = collection_internal::insertDocument(
        opCtx, collPtr, insertStmt, /*opDebug=*/nullptr, /*fromMigrate=*/false);
    if (status == ErrorCodes::DuplicateKey) {
        assertOnInconsistentDocuments(opCtx,
                                      collPtr,
                                      redact(op.toBSONForLogging()),
                                      op,
                                      idField,
                                      /*msgId=*/11869503,
                                      /*reason=*/"the _id is stored at a different record id");
    }
    uassertStatusOK(status);

    if (shouldVerifyValidationHash(opCtx, collPtr, OplogApplication::Mode::kSecondary, op)) {
        verifyValidationHash(opCtx,
                             collPtr,
                             rid,
                             /*preImage=*/boost::none,
                             newDoc,
                             /*actualHash=*/boost::none,
                             op);
    }

    LOGV2_DEBUG(11869504,
                2,
                "Applied an update oplog entry as an upsert by recordId",
                "recordId"_attr = rid,
                "oplogEntry"_attr = redact(op.toBSONForLogging()));

    UpdateResult result{/*existing=*/false,
                        /*modifiers=*/false,
                        /*numDocsModified=*/0ULL,
                        /*numMatched=*/0ULL,
                        /*upsertedObject=*/newDoc};
    if (request.shouldReturnNewDocs()) {
        result.requestedDocImage = newDoc;
    }
    return result;
}
}  // namespace

UpdateResult updateObjectByRid(OperationContext* opCtx,
                               RecordId rid,
                               const OplogEntry& op,
                               CollectionAcquisition& coll,
                               OpCounters* opCounters,
                               const BSONElement& idField,
                               OplogApplication::Mode mode,
                               UpdateRequest request,
                               bool upsert,
                               bool recordChangeStreamPreImage,
                               BSONObj& preImage,
                               CheckpointDeltaRecording deltaRecording) {
    // Whether a missing document is upserted is decided by 'upsert' alone. The request's upsert
    // flag is only meaningful to the query path, which upserts at a locally allocated RecordId, so
    // it must not be set here.
    tassert(7834903,
            "updateObjectByRid decides upserts from its 'upsert' parameter, not the request",
            !request.isUpsert());

    const CollectionPtr& collPtr = coll.getCollectionPtr();

    if (!collPtr) {
        if (mode == OplogApplication::Mode::kSecondary) {
            const auto& opObj = redact(op.toBSONForLogging());
            opCounters->gotUpdateOnMissingDoc();
            logOplogConstraintViolation(opCtx,
                                        op.getNss(),
                                        OplogConstraintViolationEnum::kUpdateOnMissingDoc,
                                        "update",
                                        opObj,
                                        /*status=*/boost::none);
            uasserted(11979201,
                      fmt::format("While applying an update oplog entry : '{}' during steady state "
                                  "replication with timestamp : '{}' and term : '{}' to a "
                                  "replicated record id collection, the collection did not exist",
                                  opObj.toString(),
                                  op.getTimestamp().toString(),
                                  op.getTerm().has_value() ? op.getTerm().value() : -1));
        }
        return noMatchUpdateResult();
    }

    auto cursor = collPtr.get()->getCursor(opCtx);
    boost::optional<Record> record = cursor->seekExact(rid);

    if (!record.has_value()) {
        invariant(!recordChangeStreamPreImage || request.shouldReturnNewDocs());
        if (mode == OplogApplication::Mode::kSecondary) {
            // The update targets a document this node does not have, so this node may have
            // diverged whether or not the update is applied as an upsert.
            const auto& opObj = redact(op.toBSONForLogging());
            opCounters->gotUpdateOnMissingDoc();
            logOplogConstraintViolation(opCtx,
                                        op.getNss(),
                                        OplogConstraintViolationEnum::kUpdateOnMissingDoc,
                                        "update",
                                        opObj,
                                        /*status=*/boost::none,
                                        /*isCappedCollection=*/collPtr->isCapped());
            // 'upsert' is only set when steady state constraints are not enforced. Capped
            // collections are excluded: inserting at a specific RecordId would break their
            // insertion order.
            // An update that must record a change stream pre-image is also
            // excluded: a missing document has no pre-image, so it fails below with the
            // inconsistency diagnostics, as the query path also fails on it.
            if (upsert && !collPtr->isCapped() && !recordChangeStreamPreImage) {
                return upsertByRid(opCtx, rid, op, coll, idField, request);
            }
            // We throw an error here instead of deferring to the typical numMatched = 0 handling
            // since this should also be a fatal error for capped collections.
            assertOnInconsistentDocuments(opCtx,
                                          collPtr,
                                          opObj,
                                          op,
                                          idField,
                                          /*msgId=*/11902401,
                                          /*reason=*/"the record was not found");
        }
        return noMatchUpdateResult();
    }

    // BSON validation of the fetched record is a steady-state consistency check, so it is only
    // enforced when oplog application is exactly-once and in-order (kSecondary), matching the
    // gating of the other by-RecordId checks in this function. It is skipped when:
    //   - the mode is not kSecondary: initial sync and recovery replay the oplog at-least-once and
    //     can transiently produce invalid BSON (for example by re-applying a non-idempotent $v:2
    //     time-series diff against an already-advanced bucket), which self-heals once application
    //     reaches a consistent point, or
    //   - the target is a resharding internal collection: these are materialized at-least-once, so
    //     the recipient commits transiently-invalid BSON without running this validation and
    //     replicates it, meaning even an exactly-once secondary must skip it.
    // See SERVER-130723 / SERVER-130080.
    if (mode == OplogApplication::Mode::kSecondary &&
        !isReshardingInternalCollection(op.getNss())) {
        auto validBSON = validateBSON(record->data.data(), record->data.size());
        uassertStatusOKWithContext(validBSON, "Received an invalid BSON object from cursor");
    }

    record->data.makeOwned();
    auto obj = Snapshotted<BSONObj>(shard_role_details::getRecoveryUnit(opCtx)->getSnapshotId(),
                                    record->data.releaseToBson());

    if (recordChangeStreamPreImage && request.shouldReturnNewDocs()) {
        // Capture the pre-image before the update mutates obj in-place. Needed for change-stream
        // pre-image recording when the caller requested the new doc (RETURN_NEW).
        preImage = obj.value().copy();
    }

    // Check for a mismatch between the _id in the oplog entry and the _id in the fetched record. A
    // difference during steady state replication is indicative of data corruption.
    auto fetchedIdField = obj.value()["_id"];
    if (!idField.binaryEqual(fetchedIdField)) {
        if (mode == OplogApplication::Mode::kSecondary) {
            const auto& opObj = redact(op.toBSONForLogging());
            opCounters->gotRecordIdsReplicatedDocIdMismatch();
            logOplogConstraintViolation(
                opCtx,
                op.getNss(),
                OplogConstraintViolationEnum::kRecordIdsReplicatedDocIdMismatch,
                "update",
                opObj,
                /*status=*/boost::none,
                /*isCappedCollection=*/collPtr->isCapped());
            // This error is always fatal regardless of steady state constraints. We throw an error
            // here instead of deferring to the typical numMatched = 0 handling since this should
            // also be a fatal error for capped collections.
            assertOnInconsistentDocuments(
                opCtx,
                collPtr,
                opObj,
                op,
                idField,
                /*msgId=*/7834902,
                /*reason=*/
                fmt::format("the record: '{}' has a different _id than we were expecting",
                            redact(obj.value()).toString()));
        }
        return noMatchUpdateResult();
    }

    // Oplog entries from the applyOps command need to set fromMigrate:true when they write to
    // orphaned documents, so we route all ApplyOps oplog application through the query system to
    // ensure correctness. This is not done for oplog entries applied on secondary nodes so we don't
    // need to do this for other oplog application modes.
    if (mode == OplogApplication::Mode::kApplyOpsCmd) {
        return doUpdate(opCtx, coll, request);
    }

    // Save the preImage size for delta size change verification.
    const int preImageSize = obj.value().objsize();

    auto [result, postImage] =
        update::parseAndTransformOplogUpdate(opCtx, coll, obj, request, rid, cursor.get());

    // The update only reads 'obj', so it is still the pre-image here.
    const boost::optional<CollectionHash> localHash = computeLocalValidationHash(
        mode, op, [&] { return computeUpdateValidationHash(obj.value(), postImage); });
    if (shouldVerifyValidationHash(opCtx, collPtr, mode, op)) {
        tassert(13629801, "Expected a local validation hash for a verified update", localHash);
        verifyValidationHash(opCtx, collPtr, rid, obj.value(), postImage, *localHash, op);
    }

    // On secondaries, verify that the size delta recorded in the oplog matches the actual size
    // change produced by the update. A mismatch indicates data inconsistency.
    if (mode == OplogApplication::Mode::kSecondary) {
        if (const auto& sizeMeta = op.getDurableReplOperation().getSizeMetadata()) {
            // Perform the verification only if the oplog entry has size metadata and the size
            // metadata contains a size delta.
            if (const auto* singleOpMeta = std::get_if<SingleOpSizeMetadata>(&sizeMeta.value());
                singleOpMeta && singleOpMeta->getSz().has_value()) {
                const int oplogSz = *singleOpMeta->getSz();
                const int actualDelta = postImage.objsize() - preImageSize;
                if (actualDelta != oplogSz) {
                    logOplogConstraintViolation(
                        opCtx,
                        op.getNss(),
                        OplogConstraintViolationEnum::kReplicatedSizeDeltaMismatch,
                        "update",
                        redact(op.toBSONForLogging()),
                        /*status=*/boost::none,
                        /*isCappedCollection=*/collPtr->isCapped());
                }
                uassert(
                    12380201,
                    fmt::format("Replicated size delta mismatch on update for ns: '{}', "
                                "uuid: '{}', rid: '{}', oplog sz: '{}', actual size delta: '{}', "
                                "opTime: '{}', oplog entry: '{}'",
                                collPtr->ns().toStringForErrorMsg(),
                                collPtr->uuid().toString(),
                                rid.toString(),
                                oplogSz,
                                actualDelta,
                                op.getOpTime().toString(),
                                redact(op.toBSONForLogging()).toString()),
                    actualDelta == oplogSz);

                if (deltaRecording == CheckpointDeltaRecording::kPerOperation) {
                    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                        [uuid = collPtr->uuid(),
                         ts = op.getOpTime().getTimestamp(),
                         actualDelta,
                         localHash](OperationContext*, boost::optional<Timestamp>) {
                            replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
                                uuid,
                                ts,
                                ReplicatedMetadataDelta{
                                    .metadata = {.sizeCount =
                                                     CollectionSizeCount{.size = actualDelta,
                                                                         .count = 0},
                                                 .hash = localHash},
                                    .state = DDLState::kNone});
                        });
                }
            } else if (singleOpMeta && singleOpMeta->getH() &&
                       deltaRecording == CheckpointDeltaRecording::kPerOperation) {
                shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                    [uuid = collPtr->uuid(), op, localHash](OperationContext*,
                                                            boost::optional<Timestamp>) {
                        recordHashOnlyDelta(uuid, op, localHash);
                    });
            }
        }
    }

    return result;
}

UpdateResult updateObject(OperationContext* opCtx,
                          const OplogEntry& op,
                          CollectionAcquisition& coll,
                          const UpdateRequest& request,
                          bool recordPreImage,
                          BSONObj& preImage) {
    const CollectionPtr& collPtr = coll.getCollectionPtr();

    if (recordPreImage) {
        // Load the document version before update to be used as the change stream pre-image since
        // the update operation will load the new version of the document.
        invariant(op.getObject2());
        auto&& documentId = *op.getObject2();

        auto documentFound = Helpers::findById(opCtx, collPtr->ns(), documentId, preImage);
        invariant(documentFound);
    }

    return doUpdate(opCtx, coll, request);
}

DeleteResult deleteObjectByRid(OperationContext* opCtx,
                               RecordId rid,
                               const OplogEntry& op,
                               CollectionAcquisition& coll,
                               OpCounters* opCounters,
                               const BSONElement& idField,
                               OplogApplication::Mode mode,
                               const DeleteRequest& request,
                               bool recordChangeStreamPreImage,
                               CheckpointDeltaRecording deltaRecording) {
    const CollectionPtr& collPtr = coll.getCollectionPtr();

    if (!collPtr) {
        if (mode == OplogApplication::Mode::kSecondary) {
            const auto& opObj = redact(op.toBSONForLogging());
            opCounters->gotDeleteFromMissingNamespace();
            logOplogConstraintViolation(opCtx,
                                        op.getNss(),
                                        OplogConstraintViolationEnum::kDeleteOnMissingNs,
                                        "delete",
                                        opObj,
                                        /*status=*/boost::none);
            uasserted(11979200,
                      fmt::format("While applying a delete oplog entry : '{}' during steady state "
                                  "replication with timestamp : '{}' and term : '{}' to a "
                                  "replicated record id collection, the collection did not exist",
                                  opObj.toString(),
                                  op.getTimestamp().toString(),
                                  op.getTerm().has_value() ? op.getTerm().value() : -1));
        }
    }

    DeleteResult result;

    Snapshotted<BSONObj> preImage;
    bool foundPreImage = collPtr->findDoc(opCtx, rid, &preImage);

    if (!foundPreImage) {
        invariant(!recordChangeStreamPreImage);
        // The record could not be found in the collection.
        if (mode == OplogApplication::Mode::kSecondary) {
            const auto& opObj = redact(op.toBSONForLogging());
            opCounters->gotDeleteWasEmpty();
            logOplogConstraintViolation(opCtx,
                                        op.getNss(),
                                        OplogConstraintViolationEnum::kDeleteWasEmpty,
                                        "update",
                                        opObj,
                                        /*status=*/boost::none,
                                        /*isCappedCollection=*/collPtr->isCapped());
            // This error is always fatal regardless of steady state constraints. We throw an error
            // here instead of deferring to the typical nDeleted = 0 handling since this should
            // be a fatal error for capped collections. We also don't need the special casing that
            // allows no-op deletes on the change streams pre-images collection or
            // config.image_collection.
            // TODO SERVER-119691 Do we need these exceptions for change streams pre-images or
            // config.image_collection.
            assertOnInconsistentDocuments(opCtx,
                                          collPtr,
                                          opObj,
                                          op,
                                          idField,
                                          /*msgId=*/11902400,
                                          /*reason=*/"the record was not found");
        }
        return {.nDeleted = 0};
    }

    // Check for a mismatch between the _id in the oplog entry and the _id
    // in the fetched record. A difference during steady state replication
    // is indicative of data corruption.
    auto fetchedIdField = preImage.value()["_id"];
    if (!idField.binaryEqual(fetchedIdField)) {
        if (mode == OplogApplication::Mode::kSecondary) {
            const auto& opObj = redact(op.toBSONForLogging());
            opCounters->gotRecordIdsReplicatedDocIdMismatch();
            logOplogConstraintViolation(
                opCtx,
                op.getNss(),
                OplogConstraintViolationEnum::kRecordIdsReplicatedDocIdMismatch,
                "delete",
                opObj,
                /*status=*/boost::none,
                /*isCappedCollection=*/collPtr->isCapped());
            // This error is always fatal regardless of steady state constraints. We throw an error
            // here instead of deferring to the typical nDeleted = 0 handling since this should also
            // be a fatal error for capped collections.
            assertOnInconsistentDocuments(
                opCtx,
                collPtr,
                opObj,
                op,
                idField,
                /*msgId=*/7835001,
                /*reason=*/
                fmt::format("the record: '{}' has a different _id than we were expecting",
                            redact(preImage.value()).toString()));
        }
        return {.nDeleted = 0};
    }

    // Oplog entries from the applyOps command need to set fromMigrate:true when they write to
    // orphaned documents, so we route ApplyOps oplog application through the query system to ensure
    // correctness. This is not done for oplog entries applied on secondary nodes so we don't need
    // to do this for other oplog application modes.
    if (mode == OplogApplication::Mode::kApplyOpsCmd) {
        return deleteObject(opCtx, coll, request);
    }

    const boost::optional<CollectionHash> localHash = computeLocalValidationHash(
        mode, op, [&] { return computeDocValidationHash(preImage.value()); });
    if (shouldVerifyValidationHash(opCtx, collPtr, mode, op)) {
        tassert(13629802, "Expected a local validation hash for a verified delete", localHash);
        verifyValidationHash(opCtx,
                             collPtr,
                             rid,
                             preImage.value(),
                             /*postImage=*/boost::none,
                             *localHash,
                             op);
    }

    // Perform the delete.
    WriteUnitOfWork wuow{opCtx};
    collection_internal::deleteDocument(
        opCtx,
        collPtr,
        preImage,
        request.getStmtId(),
        rid,
        &CurOp::get(opCtx)->debug(),
        false, /* fromMigrate */
        false, /* noWarn */
        request.getReturnDeleted() ? collection_internal::StoreDeletedDoc::On
                                   : collection_internal::StoreDeletedDoc::Off,
        CheckRecordId::Off,
        repl::ReplicationCoordinator::get(opCtx)->isRetryableWrite(opCtx)
            ? collection_internal::RetryableWrite::kYes
            : collection_internal::RetryableWrite::kNo);
    wuow.commit();

    // On secondaries, verify that the size delta recorded in the oplog matches the actual size
    // of the deleted document. A mismatch indicates data inconsistency.
    if (mode == OplogApplication::Mode::kSecondary) {
        if (const auto& sizeMeta = op.getDurableReplOperation().getSizeMetadata()) {
            if (const auto* singleOpMeta = std::get_if<SingleOpSizeMetadata>(&sizeMeta.value());
                singleOpMeta && singleOpMeta->getSz().has_value()) {
                const int oplogSz = *singleOpMeta->getSz();
                const int actualDelta = -preImage.value().objsize();
                if (actualDelta != oplogSz) {
                    logOplogConstraintViolation(
                        opCtx,
                        op.getNss(),
                        OplogConstraintViolationEnum::kReplicatedSizeDeltaMismatch,
                        "delete",
                        redact(op.toBSONForLogging()),
                        /*status=*/boost::none,
                        /*isCappedCollection=*/collPtr->isCapped());
                }
                uassert(
                    12380200,
                    fmt::format("Replicated size delta mismatch on delete for ns: '{}', "
                                "uuid: '{}', rid: '{}', oplog sz: '{}', actual size delta: '{}', "
                                "opTime: '{}', oplog entry: '{}'",
                                collPtr->ns().toStringForErrorMsg(),
                                collPtr->uuid().toString(),
                                rid.toString(),
                                oplogSz,
                                actualDelta,
                                op.getOpTime().toString(),
                                redact(op.toBSONForLogging()).toString()),
                    actualDelta == oplogSz);

                if (deltaRecording == CheckpointDeltaRecording::kPerOperation) {
                    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                        [uuid = collPtr->uuid(),
                         ts = op.getOpTime().getTimestamp(),
                         actualDelta,
                         localHash](OperationContext*, boost::optional<Timestamp>) {
                            replicated_fast_count::SizeCountCheckpointValidator::recordDelta(
                                uuid,
                                ts,
                                ReplicatedMetadataDelta{
                                    .metadata = {.sizeCount =
                                                     CollectionSizeCount{.size = actualDelta,
                                                                         .count = -1},
                                                 .hash = localHash},
                                    .state = DDLState::kNone});
                        });
                }
            } else if (singleOpMeta && singleOpMeta->getH()) {
                if (deltaRecording == CheckpointDeltaRecording::kPerOperation) {
                    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                        [uuid = collPtr->uuid(), op, localHash](OperationContext*,
                                                                boost::optional<Timestamp>) {
                            recordHashOnlyDelta(uuid, op, localHash);
                        });
                }
            }
        }
    }

    // Update nDeleted and include the preImage if it was requested.
    result.nDeleted = 1;
    if (request.getReturnDeleted()) {
        result.requestedPreImage = std::move(preImage.value());
    }
    return result;
}

// Computes the RecordId to operate on for the oplog apply update/delete fast path, or boost::none
// if the operation must go through the query path.
//
// For collections clustered on _id, the RecordId is deterministically derivable from the _id field,
// so we can bypass the query system on oplog application by deriving the RecordId and operating on
// the record store directly, exactly as the recordIdsReplicated fast path does. This covers both
// user clustered collections and time-series bucket collections (which are internally clustered on
// _id). The result is identical to the query path.
//
// The fast path is enabled by default on persistence providers that derive RecordIds
// deterministically across nodes, and otherwise gated behind an FCV-gated feature flag.
//
// A replicated RecordId from the oplog entry ('opRid') always wins. Otherwise, for an eligible
// clustered collection, the RecordId is derived from _id. 'opRid' itself is never modified: it must
// stay 'boost::none' for clustered collections (they are not recordIdsReplicated and their oplog
// entries carry no "rid" field) so the consistency tassert in applyOperation_inlock holds.
//
// Upsert oplog entries are excluded. Clustered collections can receive upsert update oplog entries
// (e.g. config.transactions, whose updates are generated with upsert:true in
// session_update_tracker.cpp), and those go through the upsert-aware query path, which inserts a
// missing document at the same RecordId derived from its _id.
boost::optional<RecordId> computeEffectiveRid(OperationContext* opCtx,
                                              const OplogEntry& op,
                                              OpTypeEnum opType,
                                              OplogApplication::Mode mode,
                                              const CollectionPtr& collection,
                                              const boost::optional<RecordId>& opRid) {
    if (opRid.has_value()) {
        return opRid;
    }
    if (!collection || mode == OplogApplication::Mode::kApplyOpsCmd ||
        op.getUpsert().value_or(false) ||
        (opType != OpTypeEnum::kUpdate && opType != OpTypeEnum::kDelete) ||
        !clustered_util::isClusteredOnId(collection->getClusteredInfo())) {
        return boost::none;
    }

    const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
    const bool clusteredFastPathEnabled = provider.shouldUseClusteredCollectionOplogFastPath() ||
        gFeatureFlagClusteredCollectionOplogApplyFastPath.isEnabled(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
    if (!clusteredFastPathEnabled) {
        return boost::none;
    }

    // For updates the _id lives in 'o2'; for deletes it lives in 'o' (the query selector).
    const BSONElement idElem = (opType == OpTypeEnum::kUpdate)
        ? (op.getObject2() ? op.getObject2()->getField("_id"sv) : BSONElement())
        : op.getObject().getField("_id"sv);
    // A well formed update (o2) or delete (o) oplog entry always carries _id, so this is only true
    // for a corrupt entry. In that case we skip deriving the rid and fall through to the query
    // path. That path uasserts on the missing _id (NoSuchKey, logging the entry) at the
    // update/delete gates, so the anomaly is still surfaced.
    if (idElem.eoo()) {
        return boost::none;
    }

    // Mirror record_id_helpers::keyForDoc(): apply the collection's default collation before
    // building the RecordId KeyString, matching what the query path does. keyForElem() accepts any
    // _id BSON type, so there is no separate malformed case.
    if (const CollatorInterface* collator = collection->getDefaultCollator()) {
        BSONObjBuilder keyBuilder;
        CollationIndexKey::collationAwareIndexKeyAppend(idElem, collator, &keyBuilder);
        return record_id_helpers::keyForElem(keyBuilder.done().firstElement());
    }
    return record_id_helpers::keyForElem(idElem);
}

// @return failure status if an update should have happened and the document DNE.
// See replset initial sync code.
Status applyOperation_inlock(OperationContext* opCtx,
                             CollectionAcquisition& collectionAcquisition,
                             const OplogEntryOrGroupedInserts& opOrGroupedInserts,
                             bool alwaysUpsert,
                             OplogApplication::Mode mode,
                             const bool isDataConsistent,
                             IncrementOpsAppliedStatsFn incrementOpsAppliedStats,
                             CheckpointDeltaRecording deltaRecording) {
    // Get the single oplog entry to be applied or the first oplog entry of grouped inserts.
    const auto& op = *opOrGroupedInserts.getOp();
    LOGV2_DEBUG(21254,
                3,
                "Applying op (or grouped inserts)",
                "op"_attr = redact(opOrGroupedInserts.toBSON()),
                "oplogApplicationMode"_attr = OplogApplication::modeToString(mode));

    // Choose opCounters based on running on standalone/primary or secondary by checking
    // whether writes are replicated.
    const bool shouldUseGlobalOpCounters =
        mode == repl::OplogApplication::Mode::kApplyOpsCmd || opCtx->writesAreReplicated();
    OpCounters* opCountersToUse =
        shouldUseGlobalOpCounters ? &globalOpCounters() : &replOpCounters();

    auto opType = op.getOpType();

    if (opType == OpTypeEnum::kNoop) {
        // no op
        if (incrementOpsAppliedStats) {
            incrementOpsAppliedStats(1);
        }

        return Status::OK();
    } else if (opType == OpTypeEnum::kKeyMaterial || opType == OpTypeEnum::kCMKRotation) {
        if (mode == OplogApplication::Mode::kSecondary ||
            mode == OplogApplication::Mode::kInitialSync || OplogApplication::inRecovering(mode)) {
            auto handler = OplogKeyEntryHandler::get(opCtx->getServiceContext());

            // We should always have a handler here, this check is to handle any shutdown ordering
            // issues We also do not expect the KeyMaterial oplog entry to have any bearing on
            // initial sync.
            if (handler) {
                auto status = handler->applyOplogEntry(opCtx, op);
                if (!status.isOK()) {
                    return status;
                }
            }
        }

        if (incrementOpsAppliedStats) {
            incrementOpsAppliedStats(1);
        }
        return Status::OK();
    }

    const bool inStableRecovery = mode == OplogApplication::Mode::kStableRecovering;
    NamespaceString requestNss;
    if (auto uuid = op.getUuid()) {
        auto catalog = CollectionCatalog::get(opCtx);
        // TODO(SERVER-103411): Investigate usage validity of CollectionPtr::CollectionPtr_UNSAFE
        const auto collection = CollectionPtr::CollectionPtr_UNSAFE(
            catalog->lookupCollectionByUUID(opCtx, uuid.value()));
        if (!collection && inStableRecovery) {
            repl::OplogApplication::checkOnOplogFailureForRecovery(
                opCtx,
                op.getNss(),
                redact(op.toBSONForLogging()),
                op.getOpTime(),
                str::stream()
                    << "(NamespaceNotFound): Failed to apply operation due to missing collection ("
                    << uuid.value() << ")");
        }

        // Invalidate the image collection if collectionUUID does not resolve and this op returns
        // a preimage or postimage. We only expect this to happen when in kInitialSync mode.
        if (!collection && op.getNeedsRetryImage()) {
            tassert(735200,
                    "mode should be in initialSync or recovering",
                    mode == OplogApplication::Mode::kInitialSync ||
                        OplogApplication::inRecovering(mode));
            writeConflictRetryWithLimit(
                opCtx,
                "applyOps_imageInvalidation",
                op.getNss(),
                [&] {
                    invariant(op.getSessionId().has_value(),
                              "Oplog entry with `needsRetryImage` should also have a session id");
                    invariant(
                        op.getTxnNumber().has_value(),
                        "Oplog entry with `needsRetryImage` should also have a transaction number");
                    WriteUnitOfWork wuow(opCtx);
                    writeToImageCollectionIfNeeded(
                        opCtx,
                        op.getSessionId().value(),
                        op.getTxnNumber().value(),
                        op.getApplyOpsTimestamp().value_or(op.getTimestamp()),
                        op.getNeedsRetryImage().value(),
                        BSONObj(),
                        getInvalidatingReason(mode, isDataConsistent));
                    wuow.commit();
                },
                mode == repl::OplogApplication::Mode::kSecondary);
        }
        uassert(ErrorCodes::NamespaceNotFound,
                str::stream() << "Failed to apply operation due to missing collection ("
                              << uuid.value() << "): " << redact(opOrGroupedInserts.toBSON()),
                collection);
        requestNss = collection->ns();
        dassert(requestNss == collectionAcquisition.nss());
        dassert(
            shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(requestNss, MODE_IX));
    } else {
        requestNss = op.getNss();
        invariant(requestNss.coll().size());
        dassert(
            shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(requestNss, MODE_IX),
            requestNss.toStringForErrorMsg());
    }

    const CollectionPtr& collection = collectionAcquisition.getCollectionPtr();

    constexpr auto ridErrMsg =
        "Unexpected recordId value for collection with ns: '{}', uuid: '{}', recordIdsReplicated: "
        "'{}' when applying oplog entry: '{}'";
    boost::optional<RecordId> opRid = op.getDurableReplOperation().getRecordId();
    if (collection &&
        (opType == OpTypeEnum::kInsert || opType == OpTypeEnum::kUpdate ||
         opType == OpTypeEnum::kDelete)) {
        if (mode == repl::OplogApplication::Mode::kApplyOpsCmd) {
            // We don't expect user applyOps with record Ids
            tassert(
                12336000,
                fmt::format(
                    "Received applyOps cmd with rid for ns: '{}', uuid: '{}', oplog entry: '{}'",
                    collection->ns().toStringForErrorMsg(),
                    collection->uuid().toString(),
                    redact(opOrGroupedInserts.toBSON()).toString()),
                !opRid.has_value());
        } else {
            // Check that the operation's 'rid' field is consistent with whether the collection is
            // using replicated record ids.
            tassert(11454701,
                    fmt::format(ridErrMsg,
                                collection->ns().toStringForErrorMsg(),
                                collection->uuid().toString(),
                                collection->areRecordIdsReplicated(),
                                redact(opOrGroupedInserts.toBSON()).toString()),
                    opRid.has_value() == collection->areRecordIdsReplicated());
        }
    }

    if (opRid.has_value()) {
        tassert(7835000, "The RecordId in an oplog entry cannot be Null", !opRid->isNull());
    }

    // For clustered-on-_id collections we can derive the RecordId from _id and use the by-rid fast
    // path instead of the query system. See computeEffectiveRid() for the full rationale and
    // gating.
    const boost::optional<RecordId> effectiveRid =
        computeEffectiveRid(opCtx, op, opType, mode, collection, opRid);

    BSONObj o = op.getObject();

    // The feature compatibility version in the server configuration collection must not change
    // during initial sync.
    if ((mode == OplogApplication::Mode::kInitialSync) &&
        requestNss == NamespaceString::kServerConfigurationNamespace) {
        std::string oID;
        auto status = bsonExtractStringField(o, "_id", &oID);
        if (status.isOK() && oID == multiversion::kParameterName) {
            return Status(ErrorCodes::OplogOperationUnsupported,
                          str::stream() << "Applying operation on feature compatibility version "
                                           "document not supported in initial sync: "
                                        << redact(opOrGroupedInserts.toBSON()));
        }
    }

    BSONObj o2;
    if (op.getObject2())
        o2 = op.getObject2().value();

    const bool haveWrappingWriteUnitOfWork =
        shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork();
    uassert(ErrorCodes::CommandNotSupportedOnView,
            str::stream() << "applyOps not supported on view: " << requestNss.toStringForErrorMsg(),
            collection || !CollectionCatalog::get(opCtx)->lookupView(opCtx, requestNss));

    const bool assignOperationTimestamp =
        shouldAssignTimestampForOplogApplication(*opCtx, haveWrappingWriteUnitOfWork, mode);
    invariant(!assignOperationTimestamp || !op.getTimestamp().isNull(),
              str::stream() << "Oplog entry did not have 'ts' field when expected: "
                            << redact(opOrGroupedInserts.toBSON()));

    auto shouldRecordChangeStreamPreImage = [&]() {
        // Should record a change stream pre-image when:
        // (1) the state of the collection is guaranteed to be consistent so it is possible to
        // compute a correct pre-image,
        // (2) and the oplog entry is not a result of chunk migration or collection resharding -
        // such entries do not get reflected as change events and it is not possible to compute a
        // correct pre-image for them.
        return collection && collection->isChangeStreamPreAndPostImagesEnabled() &&
            isDataConsistent &&
            (OplogApplication::inRecovering(mode) || mode == OplogApplication::Mode::kSecondary) &&
            !op.getFromMigrate().get_value_or(false) &&
            !requestNss.isTemporaryReshardingCollection();
    };

    switch (opType) {
        case OpTypeEnum::kInsert: {
            uassert(ErrorCodes::NamespaceNotFound,
                    str::stream() << "Failed to apply insert due to missing collection: "
                                  << redact(opOrGroupedInserts.toBSON()),
                    collection);
            if (opOrGroupedInserts.isGroupedInserts()) {
                // Grouped inserts.

                // Cannot apply an array insert with applyOps command.
                uassert(ErrorCodes::OperationFailed,
                        "Cannot apply an array insert with applyOps",
                        !opCtx->writesAreReplicated());

                const auto insertOps = opOrGroupedInserts.getGroupedInserts();
                std::vector<InsertStatement> insertObjs;
                insertObjs.reserve(insertOps.size());
                WriteUnitOfWork wuow(opCtx);
                for (const auto& iOp : insertOps) {
                    invariant(iOp->getTerm());
                    insertObjs.emplace_back(
                        iOp->getObject(), iOp->getTimestamp(), iOp->getTerm().value());
                }

                // This satisfies an assertion within insertDocuments that we are holding this lock
                // when writing to a capped collection and have reserved oplog slots. However, in
                // practice there shouldn't be any concurrency here, since all inserts to a
                // non-clustered capped collection should belong to the same batch.
                // TODO SERVER-106004: Revisit this acquisition.
                if (collection->needsCappedLock()) {
                    Lock::ResourceLock heldUntilEndOfWUOW{
                        opCtx, ResourceId(RESOURCE_METADATA, collection->ns()), MODE_X};
                }

                // If an oplog entry has a recordId, this means that the collection is a
                // recordIdReplicated collection, and therefore we should use the recordId
                // present.
                // Because this code is run on secondaries as well as on primaries that use
                // applyOps, this has the effect of preserving recordIds when applyOps is run,
                // which is intentional.
                for (size_t i = 0; i < insertObjs.size(); i++) {
                    auto optRid = insertOps[i]->getDurableReplOperation().getRecordId();

                    if (mode == repl::OplogApplication::Mode::kApplyOpsCmd) {
                        // We don't expect user applyOps with record Ids
                        tassert(12336001,
                                fmt::format("Received applyOps cmd with rid for ns: '{}', uuid: "
                                            "'{}', oplog entry: '{}'",
                                            collection->ns().toStringForErrorMsg(),
                                            collection->uuid().toString(),
                                            redact(opOrGroupedInserts.toBSON()).toString()),
                                !optRid.has_value());
                    } else {
                        // Check that the operation's 'rid' field is consistent with whether the
                        // collection is using replicated record ids.
                        tassert(11454703,
                                fmt::format(ridErrMsg,
                                            collection->ns().toStringForErrorMsg(),
                                            collection->uuid().toString(),
                                            collection->areRecordIdsReplicated(),
                                            redact(insertOps[i]->getDurableReplOperation().toBSON())
                                                .toString()),
                                optRid.has_value() == collection->areRecordIdsReplicated());
                    }
                    if (optRid) {
                        insertObjs[i].replicatedRecordId = *optRid;
                    }
                }

                OpDebug* const nullOpDebug = nullptr;
                Status status = collection_internal::insertDocuments(opCtx,
                                                                     collection,
                                                                     insertObjs.begin(),
                                                                     insertObjs.end(),
                                                                     nullOpDebug,
                                                                     /*fromMigrate=*/false);
                if (!status.isOK()) {
                    return status;
                }

                // Left empty unless an entry carries a hash.
                std::vector<boost::optional<CollectionHash>> localHashes;
                if (mode == repl::OplogApplication::Mode::kSecondary) {
                    const bool verifyHashes =
                        isValidationHashVerifiableFor(opCtx, collection, mode);
                    for (size_t i = 0; i < insertObjs.size(); i++) {
                        auto localHash = computeLocalValidationHash(mode, *insertOps[i], [&] {
                            return computeDocValidationHash(insertObjs[i].doc);
                        });
                        if (verifyHashes && getValidationHash(*insertOps[i]).has_value()) {
                            tassert(13629803,
                                    "Expected a local validation hash for a verified insert",
                                    localHash);
                        }
                        if (!localHash) {
                            continue;
                        }
                        if (localHashes.empty()) {
                            localHashes.resize(insertObjs.size());
                        }
                        localHashes[i] = localHash;
                        if (verifyHashes) {
                            const BSONObj& doc = insertObjs[i].doc;
                            verifyValidationHash(opCtx,
                                                 collection,
                                                 insertObjs[i].replicatedRecordId,
                                                 /*preImage=*/boost::none,
                                                 doc,
                                                 *localHash,
                                                 *insertOps[i]);
                        }
                    }
                }

                if (mode == repl::OplogApplication::Mode::kSecondary &&
                    deltaRecording == CheckpointDeltaRecording::kPerOperation) {
                    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                        [uuid = collection->uuid(),
                         insertObjs,
                         insertOps,
                         localHashes = std::move(localHashes)](OperationContext*,
                                                               boost::optional<Timestamp>) {
                            recordGroupedInsertDelta(uuid, insertObjs, insertOps, localHashes);
                        });
                }

                wuow.commit();
                for (size_t i = 0; i < insertObjs.size(); i++) {
                    opCountersToUse->gotInsert();
                    if (shouldUseGlobalOpCounters) {
                        ServerWriteConcernMetrics::get(opCtx)->recordWriteConcernForInsert(
                            opCtx->getWriteConcern());
                    }
                    if (incrementOpsAppliedStats) {
                        incrementOpsAppliedStats(1);
                    }
                }
            } else {
                // Single insert.
                opCountersToUse->gotInsert();
                if (shouldUseGlobalOpCounters) {
                    ServerWriteConcernMetrics::get(opCtx)->recordWriteConcernForInsert(
                        opCtx->getWriteConcern());
                }

                // No _id.
                // This indicates an issue with the upstream server:
                //     The oplog entry is corrupted; or
                //     The version of the upstream server is obsolete.
                uassert(ErrorCodes::NoSuchKey,
                        str::stream() << "Failed to apply insert due to missing _id: "
                                      << redact(op.toBSONForLogging()),
                        o.hasField("_id"));

                // TODO SERVER-117929 fix comment and logic for applyOps command.
                // Notice: Below comment may be missleading with respect to applyOps commands as
                // they don't seem to have a wrapping WriteUnitOfWork as indicated below. In the
                // same way, the flow the applyOps command is not what we could anticipate from
                // the comment as applyOps commands will have needToDoUpsert = false unless it
                // encounters a DuplicateKey error.
                //
                // 1. Insert if
                //   a) we do not have a wrapping WriteUnitOfWork, which implies we are not part of
                //      an "applyOps" command, OR
                //   b) we are part of a multi-document transaction[1], OR
                //
                // 2. Upsert[2] if
                //   a) we have a wrapping WriteUnitOfWork AND we are not part of a transaction,
                //      which implies we are part of an "applyOps" command, OR
                //   b) the previous insert failed with a DuplicateKey error AND we are not part
                //      a transaction AND either we are not in steady state replication mode OR
                //      the oplogApplicationEnforcesSteadyStateConstraints parameter is false.
                //
                // [1] Transactions should not convert inserts to upserts because on secondaries
                //     they will perform a lookup that never occurred on the primary. This may cause
                //     an unintended prepare conflict and block replication. For this reason,
                //     transactions should always fail with DuplicateKey errors and never retry
                //     inserts as upserts.
                // [2] This upsert behavior exists to support idempotency guarantees outside
                //     steady-state replication and existing users of applyOps.

                const bool inTxn = opCtx->inMultiDocumentTransaction();
                bool needToDoUpsert = haveWrappingWriteUnitOfWork && !inTxn;

                Timestamp timestamp;
                if (assignOperationTimestamp) {
                    timestamp = op.getTimestamp();
                }

                if (!needToDoUpsert) {
                    WriteUnitOfWork wuow(opCtx);

                    // Do not use supplied timestamps if running through applyOps, as that would
                    // allow a user to dictate what timestamps appear in the oplog.
                    InsertStatement insertStmt(o);
                    if (collection->needsCappedLock()) {
                        Lock::ResourceLock heldUntilEndOfWUOW{
                            opCtx, ResourceId(RESOURCE_METADATA, collection->ns()), MODE_X};
                    }
                    if (assignOperationTimestamp) {
                        invariant(op.getTerm());
                        insertStmt.oplogSlot = OpTime(op.getTimestamp(), op.getTerm().value());
                    } else if (!repl::ReplicationCoordinator::get(opCtx)->isOplogDisabledFor(
                                   opCtx, collection->ns()) &&
                               !BatchedWriteContext::get(opCtx).writesAreBatched()) {
                        // Primaries processing inserts always pre-allocate timestamps. For parity,
                        // we also pre-allocate timestamps for an `applyOps` of insert oplog
                        // entries. This parity is meaningful for capped collections where the
                        // insert may result in a delete that becomes replicated. However, we can
                        // skip this if oplog entries are being grouped because the timestamp will
                        // be allocated at commit time.
                        auto oplogInfo = LocalOplogInfo::get(opCtx);
                        auto oplogSlots = oplogInfo->getNextOpTimes(opCtx, /*count=*/1);
                        insertStmt.oplogSlot = oplogSlots.front();
                    }

                    // If an oplog entry has a recordId, this means that the collection is a
                    // recordIdReplicated collection, and therefore we should use the recordId
                    // present.
                    if (opRid.has_value()) {
                        insertStmt.replicatedRecordId = *opRid;
                    }
                    OpDebug* const nullOpDebug = nullptr;
                    Status status = collection_internal::insertDocument(
                        opCtx, collection, insertStmt, nullOpDebug, /*fromMigrate=*/false);

                    if (status.isOK()) {
                        const boost::optional<CollectionHash> localHash =
                            computeLocalValidationHash(
                                mode, op, [&] { return computeDocValidationHash(o); });
                        if (shouldVerifyValidationHash(opCtx, collection, mode, op)) {
                            tassert(13629804,
                                    "Expected a local validation hash for a verified insert",
                                    localHash);
                            verifyValidationHash(opCtx,
                                                 collection,
                                                 insertStmt.replicatedRecordId,
                                                 /*preImage=*/boost::none,
                                                 o,
                                                 *localHash,
                                                 op);
                        }
                        if (mode == OplogApplication::Mode::kSecondary &&
                            deltaRecording == CheckpointDeltaRecording::kPerOperation) {
                            shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                                [uuid = collection->uuid(), op, o, localHash](
                                    OperationContext*, boost::optional<Timestamp>) {
                                    recordSingleInsertDelta(uuid, op, o, localHash);
                                });
                        }
                        wuow.commit();
                    } else if (status == ErrorCodes::DuplicateKey) {
                        // Transactions cannot be retried as upserts once they fail with a duplicate
                        // key error.
                        if (inTxn) {
                            return status;
                        }
                        if (mode == OplogApplication::Mode::kSecondary) {
                            const auto& opObj = redact(op.toBSONForLogging());
                            const bool enforcesSteadyStateConstraints =
                                oplogApplicationEnforcesSteadyStateConstraints.load();
                            // Capped collections may have diverged between nodes, so we tolerate
                            // this violation by retrying the insert as an upsert below. That only
                            // happens when we aren't enforcing steady state constraints (otherwise
                            // we return the DuplicateKey error) and the collection doesn't
                            // replicate recordIds (otherwise this is fatal).
                            const bool cappedViolationIsTolerated = collection->isCapped() &&
                                !enforcesSteadyStateConstraints && !opRid.has_value();

                            opCountersToUse->gotInsertOnExistingDoc();
                            logOplogConstraintViolation(
                                opCtx,
                                op.getNss(),
                                OplogConstraintViolationEnum::kInsertOnExistingDoc,
                                "insert",
                                opObj,
                                /*status=*/boost::none,
                                /*isCappedCollection=*/collection->isCapped(),
                                cappedViolationIsTolerated);

                            if (enforcesSteadyStateConstraints) {
                                return status;
                            }
                        } else if (inStableRecovery) {
                            repl::OplogApplication::checkOnOplogFailureForRecovery(
                                opCtx,
                                op.getNss(),
                                redact(op.toBSONForLogging()),
                                op.getOpTime(),
                                redact(status));
                        } else if (mode == OplogApplication::Mode::kInitialSync) {
                            LOGV2_DEBUG(
                                8776800,
                                1,
                                "INFO: Skipping insert with duplicate key during initial sync.",
                                "oplogEntry"_attr = redact(op.toBSONForLogging()));

                            // Upon encountering a DuplicateKey error during the initial sync we
                            // skip the record. Skipping an insert oplog does not produce any
                            // unintended consequences as it is equivalent to having the
                            // beginApplyingTimestamp set after it. That is a valid state we could
                            // have received on the initial sync.
                            return Status::OK();
                        }

                        if (opRid.has_value()) {
                            // For collections with replicated recordIds we are taking the hard
                            // stance in steady state that getting a DuplicatedKey error while
                            // applying an insert oplog entry is a constraint violation.
                            BSONObj docByRid;
                            Snapshotted<BSONObj> snapRidDoc;
                            if (collection->findDoc(opCtx, *opRid, &snapRidDoc)) {
                                docByRid = snapRidDoc.value();
                            }

                            BSONObj docById;
                            auto ridOfDocById =
                                Helpers::findById(opCtx, collection, o["_id"].wrap());
                            if (!ridOfDocById.isNull()) {
                                Snapshotted<BSONObj> snapIdDoc;
                                if (collection->findDoc(opCtx, ridOfDocById, &snapIdDoc)) {
                                    docById = snapIdDoc.value();
                                }
                            }
                            LOGV2_FATAL_NOTRACE(
                                8830900,
                                "Got DuplicateKey error while applying insert "
                                "oplog entry with recordId",
                                "oplogEntry"_attr = redact(op.toBSONForLogging()),
                                "existingDocByOpRid"_attr =
                                    !docByRid.isEmpty() ? redact(docByRid).toString() : "Not found",
                                "existingDocByOpId"_attr =
                                    !docById.isEmpty() ? redact(docById).toString() : "Not found",
                                "existingDocByIdRecordId"_attr = ridOfDocById,
                                "opTime"_attr = op.getOpTime());
                        } else {
                            // Continue to the next block to retry the operation as an upsert.
                            needToDoUpsert = true;
                        }
                    } else {
                        return status;
                    }
                }

                // Now see if we need to do an upsert.
                if (needToDoUpsert) {
                    // Do update on DuplicateKey errors.
                    // This will only be on the _id field in replication,
                    // since we disable non-_id unique constraint violations.
                    BSONObjBuilder b;
                    b.append(o.getField("_id"));

                    auto request = UpdateRequest();
                    request.setNamespaceString(requestNss);
                    request.setQuery(b.done());
                    request.setUpdateModification(
                        write_ops::UpdateModification::parseFromClassicUpdate(o));
                    request.setUpsert();
                    request.setFromOplogApplication(true);
                    request.setYieldPolicy(PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY);

                    writeConflictRetryWithLimit(
                        opCtx,
                        "applyOps_upsert",
                        op.getNss(),
                        [&] {
                            WriteUnitOfWork wuow(opCtx);
                            // If `haveWrappingWriteUnitOfWork` is true, do not timestamp the write.
                            if (assignOperationTimestamp && timestamp != Timestamp::min()) {
                                uassertStatusOK(
                                    shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(
                                        timestamp));
                            }

                            UpdateResult res = doUpdate(opCtx, collectionAcquisition, request);
                            if (res.numMatched == 0 && res.upsertedId.isEmpty()) {
                                LOGV2_ERROR(
                                    21257,
                                    "No document was updated even though we got a DuplicateKey "
                                    "error when inserting");
                                fassertFailedNoTrace(28750);
                            }

                            ScopedDebugInfo inTxnDbg("inTxn", inTxn);
                            ScopedDebugInfo assignOperationTimestampDbg("assignOperationTimestamp",
                                                                        assignOperationTimestamp);
                            ScopedDebugInfo timestampDbg("operationTimestamp", timestamp);

                            wuow.commit();
                        },
                        mode == repl::OplogApplication::Mode::kSecondary);
                }

                if (incrementOpsAppliedStats) {
                    incrementOpsAppliedStats(1);
                }
            }
            break;
        }
        case OpTypeEnum::kUpdate: {
            opCountersToUse->gotUpdate();
            if (shouldUseGlobalOpCounters) {
                ServerWriteConcernMetrics::get(opCtx)->recordWriteConcernForUpdate(
                    opCtx->getWriteConcern());
            }

            auto idField = o2["_id"];
            uassert(ErrorCodes::NoSuchKey,
                    str::stream() << "Failed to apply update due to missing _id: "
                                  << redact(op.toBSONForLogging()),
                    !idField.eoo());

            // The o2 field may contain additional fields besides the _id (like the shard key
            // fields), but we want to do the update by just _id so we can take advantage of the
            // the Express executor.
            BSONObj updateCriteria = idField.wrap();

            const bool upsertOplogEntry = op.getUpsert().value_or(false);
            // The upsert flag is only set on applyOps entries and on config.transactions updates
            // derived during oplog application, and neither carries a replicated RecordId.
            tassert(7834905,
                    "Oplog entries with upsert:true are not allowed to also contain a RecordId",
                    !upsertOplogEntry || !opRid.has_value());
            // An update is converted to an upsert when steady state constraints are not enforced.
            // The query path upserts through the request, and the RecordId path, which inserts a
            // missing document at that RecordId, is told directly.
            const bool upsert = alwaysUpsert || upsertOplogEntry;
            auto request = UpdateRequest();
            request.setNamespaceString(requestNss);
            request.setQuery(updateCriteria);
            // If we are in steady state and the update is on a timeseries bucket collection, we can
            // enable some optimizations in diff application. In some cases, like during tenant
            // migration or $_internalApplyOplogUpdate update, we can for some reason generate
            // entries for timeseries bucket collections which still rely on the idempotency
            // guarantee, which then means we shouldn't apply these optimizations.
            write_ops::UpdateModification::DiffOptions options;
            if (mode == OplogApplication::Mode::kSecondary && collection &&
                collection->getTimeseriesOptions() && !op.getCheckExistenceForDiffInsert()) {
                options.mustCheckExistenceForInsertOperations = false;
            }
            auto updateMod = write_ops::UpdateModification::parseFromOplogEntry(o, options);

            request.setUpdateModification(std::move(updateMod));
            request.setUpsert(upsert && !effectiveRid.has_value());
            request.setFromOplogApplication(true);
            request.setYieldPolicy(PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY);
            if (mode != OplogApplication::Mode::kInitialSync && isDataConsistent) {
                if (op.getNeedsRetryImage() == repl::RetryImageEnum::kPreImage) {
                    request.setReturnDocs(UpdateRequest::ReturnDocOption::RETURN_OLD);
                } else if (op.getNeedsRetryImage() == repl::RetryImageEnum::kPostImage) {
                    request.setReturnDocs(UpdateRequest::ReturnDocOption::RETURN_NEW);
                }
            }

            // Determine if a change stream pre-image has to be recorded for the oplog entry.
            const bool recordChangeStreamPreImage = shouldRecordChangeStreamPreImage();
            BSONObj changeStreamPreImage;
            if (recordChangeStreamPreImage && !request.shouldReturnNewDocs()) {
                // The new version of the document to be loaded was not requested - request
                // returning of the document version before update to be used as change stream
                // pre-image.
                request.setReturnDocs(UpdateRequest::ReturnDocOption::RETURN_OLD);
            }

            Timestamp timestamp;
            if (assignOperationTimestamp) {
                timestamp = op.getTimestamp();
            }

            // Operations that were part of a retryable findAndModify have two formats for
            // replicating pre/post images. The classic format has primaries writing explicit noop
            // oplog entries that contain the necessary details for reconstructed a response to a
            // retried operation.
            //
            // In the new format, we "implicitly" replicate the necessary data. Oplog entries may
            // contain an optional field, `needsRetryImage` with a value of `preImage` or
            // `postImage`. When applying these oplog entries, we also retrieve the pre/post image
            // retrieved by the query system and write that value into `config.image_collection` as
            // part of the same oplog application transaction. The `config.image_collection`
            // documents are keyed by the oplog entries logical session id, which is the same as the
            // `config.transactions` table.
            //
            // Batches of oplog entries can contain multiple oplog entries from the same logical
            // session. Thus updates to `config.image_collection` documents can be
            // concurrent. Secondaries already coalesce (read: intentionally ignore) some writes to
            // `config.transactions`, we may also omit some writes to `config.image_collection`, so
            // long as the last write persists.  We handle this in the oplog applier by allowing
            // only one write (whether implicit update or explicit delete) to
            // config.image_collection per applier batch.  This works in the case of rollback
            // because we are only allowed to retry the latest find-and-modify operation on a
            // session; any images lost to rollback would have had the wrong transaction ID and
            // thus not been legal to use anyway
            //
            // On the primary, we are assured the writes to this collection are ordered because
            // the logical session ID being written is checked out when we do the write.
            // We can still get a write conflict on the primary as a delete done as part of expired
            // session cleanup can race with a use of the expired session.
            auto status = writeConflictRetryWithLimit(
                opCtx,
                "applyOps_update",
                op.getNss(),
                [&] {
                    auto write_status = Status::OK();
                    WriteUnitOfWork wuow(opCtx);
                    if (timestamp != Timestamp::min()) {
                        uassertStatusOK(
                            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(timestamp));
                    }

                    UpdateResult ur = [&]() {
                        if (effectiveRid.has_value()) {
                            return updateObjectByRid(opCtx,
                                                     *effectiveRid,
                                                     op,
                                                     collectionAcquisition,
                                                     opCountersToUse,
                                                     idField,
                                                     mode,
                                                     request,
                                                     upsert,
                                                     recordChangeStreamPreImage,
                                                     changeStreamPreImage,
                                                     deltaRecording);
                        } else {
                            bool recordPreImage =
                                recordChangeStreamPreImage && request.shouldReturnNewDocs();
                            return updateObject(opCtx,
                                                op,
                                                collectionAcquisition,
                                                request,
                                                recordPreImage,
                                                changeStreamPreImage);
                        }
                    }();
                    if (ur.numMatched == 0 && ur.upsertedId.isEmpty()) {
                        if (collection && collection->isCapped() &&
                            mode == OplogApplication::Mode::kSecondary && !opRid.has_value()) {
                            // We can't assume there was a problem when the collection is capped,
                            // because the item may have been deleted by the cappedDeleter.  This
                            // only matters for steady-state mode, because all errors on missing
                            // updates are ignored at a higher level for recovery and initial sync.
                            // Capped collections with Replicated RecordIds should be the same on
                            // every node so we don't allow this leniency.
                            logOplogConstraintViolation(
                                opCtx,
                                op.getNss(),
                                OplogConstraintViolationEnum::kUpdateWasEmpty,
                                "update",
                                redact(op.toBSONForLogging()),
                                /*status=*/boost::none,
                                /*isCappedCollection=*/true,
                                /*cappedViolationIsTolerated=*/true);

                        } else {
                            // this could happen benignly on an oplog duplicate replay of an upsert
                            // (because we are idempotent), if a regular non-mod update fails the
                            // item is (presumably) missing.
                            if (!upsert) {
                                static constexpr char msg[] = "Update of non-mod failed";
                                LOGV2_ERROR(21260, msg, "op"_attr = redact(op.toBSONForLogging()));
                                write_status = Status(
                                    ErrorCodes::UpdateOperationFailed,
                                    str::stream() << msg << ": " << redact(op.toBSONForLogging()));
                            }
                        }
                    } else if (!upsertOplogEntry && !ur.upsertedId.isEmpty() &&
                               !effectiveRid.has_value()) {
                        // This indicates the query path upconverted an update to an upsert, and it
                        // did indeed upsert. The RecordId path reports this in updateObjectByRid.
                        if (collection && collection->isCapped()) {
                            // This can happen benignly if the document was already removed from
                            // this node's copy of the capped collection, so it is logged separately
                            // from other constraint violations.
                            if (mode == OplogApplication::Mode::kSecondary) {
                                logOplogConstraintViolation(
                                    opCtx,
                                    op.getNss(),
                                    OplogConstraintViolationEnum::kUpdateOnMissingDoc,
                                    "update",
                                    redact(op.toBSONForLogging()),
                                    /*status=*/boost::none,
                                    /*isCappedCollection=*/true,
                                    /*cappedViolationIsTolerated=*/true);
                            }
                        } else if (mode == OplogApplication::Mode::kSecondary) {
                            // In steady state mode this is unexpected.
                            opCountersToUse->gotUpdateOnMissingDoc();
                            logOplogConstraintViolation(
                                opCtx,
                                op.getNss(),
                                OplogConstraintViolationEnum::kUpdateOnMissingDoc,
                                "update",
                                redact(op.toBSONForLogging()),
                                /*status=*/boost::none);

                            // We shouldn't be doing upserts in secondary mode when enforcing steady
                            // state constraints.
                            invariant(!oplogApplicationEnforcesSteadyStateConstraints.load());
                        } else if (inStableRecovery) {
                            repl::OplogApplication::checkOnOplogFailureForRecovery(
                                opCtx,
                                op.getNss(),
                                redact(op.toBSONForLogging()),
                                op.getOpTime(),
                                std::string{repl::kUpdateOnMissingDocMsg});
                        } else if (mode == OplogApplication::Mode::kInitialSync) {
                            // TODO (SERVER-87994): Revisit the verbosity of the logging.
                            LOGV2_DEBUG(
                                8776803,
                                1,
                                "INFO: InitialSync oplog application upconverted an update to "
                                "an upsert.",
                                "oplogEntry"_attr = redact(op.toBSONForLogging()));
                        }
                    }

                    if (op.getNeedsRetryImage()) {
                        invariant(
                            op.getSessionId().has_value(),
                            "Oplog entry with `needsRetryImage` should also have a session id");
                        invariant(op.getTxnNumber().has_value(),
                                  "Oplog entry with `needsRetryImage` should also have a "
                                  "transaction number");
                        writeToImageCollectionIfNeeded(
                            opCtx,
                            op.getSessionId().value(),
                            op.getTxnNumber().value(),
                            op.getApplyOpsTimestamp().value_or(op.getTimestamp()),
                            op.getNeedsRetryImage().value(),
                            // If we did not request an image because we're in
                            // initial sync, the value passed in here is conveniently
                            // the empty BSONObj.
                            ur.requestedDocImage,
                            getInvalidatingReason(mode, isDataConsistent));
                    }

                    if (recordChangeStreamPreImage) {
                        if (!request.shouldReturnNewDocs()) {
                            // A document version before update was loaded by the update operation.
                            invariant(!ur.requestedDocImage.isEmpty());
                            changeStreamPreImage = ur.requestedDocImage;
                        }

                        // Write a pre-image of a document for change streams.
                        writeChangeStreamPreImage(opCtx, collection, op, changeStreamPreImage);
                    }

                    wuow.commit();
                    return write_status;
                },
                mode == repl::OplogApplication::Mode::kSecondary);

            if (!status.isOK()) {
                if (inStableRecovery) {
                    repl::OplogApplication::checkOnOplogFailureForRecovery(
                        opCtx,
                        op.getNss(),
                        redact(op.toBSONForLogging()),
                        op.getOpTime(),
                        redact(status));
                } else if (mode == OplogApplication::Mode::kInitialSync) {
                    // TODO (SERVER-87994): Revisit the verbosity of the logging.
                    LOGV2_DEBUG(8776801,
                                1,
                                "INFO: Error applying operation while initialSync.",
                                "oplogEntry"_attr = redact(op.toBSONForLogging()),
                                "error"_attr = redact(status));
                }
                return status;
            }

            if (incrementOpsAppliedStats) {
                incrementOpsAppliedStats(1);
            }
            break;
        }
        case OpTypeEnum::kDelete: {
            opCountersToUse->gotDelete();
            if (shouldUseGlobalOpCounters) {
                ServerWriteConcernMetrics::get(opCtx)->recordWriteConcernForDelete(
                    opCtx->getWriteConcern());
            }

            auto idField = o["_id"];
            uassert(ErrorCodes::NoSuchKey,
                    str::stream() << "Failed to apply delete due to missing _id: "
                                  << redact(op.toBSONForLogging()),
                    !idField.eoo());

            // The o field may contain additional fields besides the _id (like the shard key
            // fields), but we want to do the delete by just _id so we can take advantage of the
            // Express executor.
            BSONObj deleteCriteria = idField.wrap();

            Timestamp timestamp;
            if (assignOperationTimestamp) {
                timestamp = op.getTimestamp();
            }

            // Determine if a change stream pre-image has to be recorded for the oplog entry.
            const bool recordChangeStreamPreImage = shouldRecordChangeStreamPreImage();

            writeConflictRetryWithLimit(
                opCtx,
                "applyOps_delete",
                op.getNss(),
                [&] {
                    WriteUnitOfWork wuow(opCtx);
                    if (timestamp != Timestamp::min()) {
                        uassertStatusOK(
                            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(timestamp));
                    }

                    DeleteRequest request;
                    request.setNsString(requestNss);
                    request.setQuery(deleteCriteria);
                    request.setYieldPolicy(PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY);
                    if (mode != OplogApplication::Mode::kInitialSync &&
                        op.getNeedsRetryImage() == repl::RetryImageEnum::kPreImage &&
                        isDataConsistent) {
                        // When in initial sync, we'll pass an empty image into
                        // `writeToImageCollectionIfNeeded`.
                        request.setReturnDeleted(true);
                    }

                    if (recordChangeStreamPreImage) {
                        // Request loading of the document version before delete operation to be
                        // used as change stream pre-image.
                        request.setReturnDeleted(true);
                    }

                    // If we have a RecordId (replicated, or derived from _id for clustered
                    // collections), we can bypass the query system and fetch and delete the
                    // document using the storage and collection APIs.
                    DeleteResult result;
                    if (effectiveRid.has_value()) {
                        result = deleteObjectByRid(opCtx,
                                                   *effectiveRid,
                                                   op,
                                                   collectionAcquisition,
                                                   opCountersToUse,
                                                   idField,
                                                   mode,
                                                   request,
                                                   recordChangeStreamPreImage,
                                                   deltaRecording);
                    } else {
                        // Run an Express delete by _id query.
                        result = deleteObject(opCtx, collectionAcquisition, request);
                    }
                    if (op.getNeedsRetryImage()) {
                        // Even if `result.nDeleted` is 0, we want to perform a write to the
                        // imageCollection to advance the txnNumber/ts and invalidate the image.
                        // This isn't strictly necessary for correctness -- the
                        // `config.transactions` table is responsible for whether to retry. The
                        // motivation here is to simply reduce the number of states related
                        // documents in the two collections can be in.
                        invariant(op.getSessionId().has_value());
                        invariant(op.getTxnNumber().has_value());
                        writeToImageCollectionIfNeeded(
                            opCtx,
                            op.getSessionId().value(),
                            op.getTxnNumber().value(),
                            op.getApplyOpsTimestamp().value_or(op.getTimestamp()),
                            repl::RetryImageEnum::kPreImage,
                            result.requestedPreImage.value_or(BSONObj()),
                            getInvalidatingReason(mode, isDataConsistent));
                    }

                    if (recordChangeStreamPreImage) {
                        invariant(result.requestedPreImage);
                        writeChangeStreamPreImage(
                            opCtx, collection, op, *(result.requestedPreImage));
                    }

                    if (result.nDeleted == 0) {
                        const auto errMsg = !collection
                            ? str::stream() << "(NamespaceNotFound): Failed to apply operation due "
                                               "to missing collection ("
                                            << requestNss.toStringForErrorMsg() << ")"
                            : "Applied a delete which did not delete anything."s;
                        if (inStableRecovery) {
                            repl::OplogApplication::checkOnOplogFailureForRecovery(
                                opCtx,
                                op.getNss(),
                                redact(op.toBSONForLogging()),
                                op.getOpTime(),
                                errMsg);
                        } else if (mode == OplogApplication::Mode::kInitialSync) {
                            // TODO (SERVER-87994): Revisit the verbosity of the logging.
                            LOGV2_DEBUG(8776802,
                                        1,
                                        "INFO: Error applying operation while initialSync.",
                                        "oplogEntry"_attr = redact(op.toBSONForLogging()),
                                        "error"_attr = errMsg);
                        }
                    }
                    // TODO SERVER-119664 Can we stop allowing no-op pre-images collection deletes
                    // when replicated truncates are enabled?
                    // It is legal for a delete operation on the pre-images collection to delete
                    // zero documents - pre-image collections are not guaranteed to contain the same
                    // set of documents at all times. The same holds for change-collections as they
                    // both rely on unreplicated deletes.
                    //
                    // It is also legal for a delete operation on the config.image_collection (used
                    // for find-and-modify retries) to delete zero documents.  Since we do not write
                    // updates to this collection which are in the same batch as later deletes, a
                    // rollback to the middle of a batch with both an update and a delete may result
                    // in a missing document, which may be later deleted.
                    if (result.nDeleted == 0 && mode == OplogApplication::Mode::kSecondary &&
                        !requestNss.isChangeStreamPreImagesCollection() &&
                        !requestNss.isConfigImagesCollection()) {
                        // In FCV 4.4, each node is responsible for deleting the excess documents in
                        // capped collections. This implies that capped deletes may not be
                        // synchronized between nodes at times. When upgraded to FCV 5.0, the
                        // primary will generate delete oplog entries for capped collections.
                        // However, if any secondary was behind in deleting excess documents while
                        // in FCV 4.4, the primary would have no way of knowing and it would delete
                        // the first document it sees locally. Eventually, when secondaries step up
                        // and start deleting capped documents, they will first delete previously
                        // missed documents that may already be deleted on other nodes. For this
                        // reason we skip returning NoSuchKey for capped collections when oplog
                        // application is enforcing steady state constraints.
                        bool isCapped = false;
                        const auto& opObj = redact(op.toBSONForLogging());
                        if (collection) {
                            isCapped = collection->isCapped();
                            opCountersToUse->gotDeleteWasEmpty();
                            logOplogConstraintViolation(
                                opCtx,
                                op.getNss(),
                                OplogConstraintViolationEnum::kDeleteWasEmpty,
                                "delete",
                                opObj,
                                /*status=*/boost::none,
                                /*isCappedCollection=*/isCapped,
                                /*cappedViolationIsTolerated=*/isCapped);
                        } else {
                            opCountersToUse->gotDeleteFromMissingNamespace();
                            logOplogConstraintViolation(
                                opCtx,
                                op.getNss(),
                                OplogConstraintViolationEnum::kDeleteOnMissingNs,
                                "delete",
                                opObj,
                                /*status=*/boost::none);
                        }

                        if (!isCapped) {
                            // This error is fatal when we are enforcing steady state constraints
                            // for non-capped collections.
                            uassert(collection ? ErrorCodes::NoSuchKey
                                               : ErrorCodes::NamespaceNotFound,
                                    str::stream()
                                        << "Applied a delete which did not delete anything in "
                                           "steady state replication : "
                                        << redact(op.toBSONForLogging()),
                                    !oplogApplicationEnforcesSteadyStateConstraints.load());
                        }
                    }
                    wuow.commit();
                },
                mode == repl::OplogApplication::Mode::kSecondary);

            if (incrementOpsAppliedStats) {
                incrementOpsAppliedStats(1);
            }
            break;
        }
        default: {
            // Commands are processed in applyCommand_inlock().
            invariant(false, str::stream() << "Unsupported opType " << idl::serialize(opType));
        }
    }

    return Status::OK();
}

Status applyContainerOperations(OperationContext* opCtx,
                                std::span<const ApplierOperation> ops,
                                OplogApplication::Mode mode) {
    uassert(12337300, "applyContainerOperations requires at least one op", !ops.empty());

    // A replicated fast count store can legitimately diverge from the state the sync source's oplog
    // assumes, so mismatching writes to fast count idents self-heal: an update of a missing key
    // inserts, an insert of an existing key updates, and a delete of a missing key is a no-op. This
    // applies:
    //  - During initial sync oplog application, where the seeded store reflects the sync source's
    //    state at clone time rather than at each replayed flush.
    //  - In any mode when the persistence provider relaxes container oplog constraints:
    //    listCollections seeding cannot transfer entries for namespaces initial sync does not clone
    //    (such as collections have been dropped but not yet flushed or the oplog since it is in the
    //    local db and has a unique uuid on each node)
    const bool allowFastCountSelfHealing = mode == OplogApplication::Mode::kInitialSync ||
        rss::ReplicatedStorageService::get(opCtx)
            .getPersistenceProvider()
            .relaxContainerOplogConstraints();

    const auto& firstOp = ops.front();
    auto* engine = opCtx->getServiceContext()->getStorageEngine();
    auto* ru = shard_role_details::getRecoveryUnit(opCtx);

    const bool alreadyInWriteUnitOfWork =
        shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork();
    const bool assignOperationTimestamp =
        shouldAssignTimestampForOplogApplication(*opCtx, alreadyInWriteUnitOfWork, mode);
    // Commit at getTimestamp(), the timestamp the whole applyOps chain commits at (the chain's
    // terminal entry optime), so these container ops commit together with the rest of the chain.
    // getApplyOpsTimestamp() is instead the optime of the individual applyOps entry an op was
    // extracted from; committing there would split the chain across different timestamps. The two
    // are equal when the chain is a single applyOps entry.
    const auto timestamp = firstOp->getTimestamp();
    // If it is determined we need to set a timestamp for this operation, there should be one. It's
    // possible for 'assignOperationTimestamp' to be false while a timestamp is supplied, we will
    // ignore it below.
    uassert(11348300,
            str::stream() << "Oplog entry did not have 'ts' field when expected: "
                          << redact(firstOp->toBSONForLogging()),
            !assignOperationTimestamp || !timestamp.isNull());

    // TODO SERVER-127343: Is this the best way to handle this edge case?
    // Container ops that target a 'local' collection must not be re-logged to the oplog. The op
    // observer otherwise uses the reserved admin.$container namespace to gate replication,
    // which would incorrectly attempt to reserve an oplog slot even though the underlying
    // collection is unreplicated (and the surrounding DBLock only declared a LocalWrite intent).
    //
    // Internal container writes always use the admin.$container namespace so this is only possible
    // for container writes from applyOps. The block is placed after the timestamp-assignment
    // decision above, which keys off of writesAreReplicated().
    boost::optional<UnreplicatedWritesBlock> unreplicatedWritesBlock;
    if (firstOp->getNss().isLocalDB()) {
        unreplicatedWritesBlock.emplace(opCtx);
    }

    WriteUnitOfWork wuow{opCtx};
    if (assignOperationTimestamp && !timestamp.isNull()) {
        const auto existingTimestamp = ru->getCommitTimestamp();
        // If there is an existing timestamp, it must match the timestamp we are trying to set.
        uassert(11348301,
                str::stream() << "Existing commit timestamp " << existingTimestamp.toString()
                              << " does not match container operation timestamp "
                              << timestamp.toString(),
                existingTimestamp.isNull() || existingTimestamp == timestamp);

        if (existingTimestamp.isNull()) {
            uassertStatusOK(ru->setTimestamp(timestamp));
        }
    }

    auto getCursor = [&,
                      cursor = std::unique_ptr<KVEngineDirectCrudCursor>{},
                      prevPolicy = BlindWritePolicy::nonBlind,
                      prevIdent = ""sv](std::string_view ident) mutable {
        // Sample the blind-write policy from the engine. On a primary, the engine returns
        // nonBlind unconditionally, so primary writes always perform the storage-engine
        // existence check. On a standby applying an op the primary already validated, the
        // engine samples blind with probability gWiredTigerBlindWriteRatio (default 0.999),
        // skipping the read-before-write on layered tables for inserts and updates.
        const auto policy = engine->getEngine()->chooseBlindWritePolicy(opCtx);
        if (!cursor || policy != prevPolicy || ident != prevIdent) {
            cursor = engine->getEngine()->getDirectCursor(*ru, ident, policy);
            prevPolicy = policy;
            prevIdent = ident;
        }
        return cursor.get();
    };

    for (const auto& op : ops) {
        uassert(12337301,
                str::stream() << "applyContainerOperations requires container ops, found "
                              << idl::serialize(op->getOpType()),
                op->isContainerOpType());
        uassert(12337302,
                str::stream() << "Grouped container ops must share a commit timestamp. Found "
                              << op->getTimestamp().toString() << " but expected "
                              << timestamp.toString(),
                op->getTimestamp() == timestamp);

        const auto ident = *op->getContainer();
        auto cursor = getCursor(ident);
        const BSONObj o = op->getObject();
        Status s = Status::OK();

        auto* opObserver = opCtx->getServiceContext()->getOpObserver();

        // The packed (array 'k' and/or 'v') branches below are only reachable from callers that
        // apply serially: applyOps, and prepared transactions in recovery and initial sync.
        // expandBatchedContainerOps() unrolls packed entries before writer assignment, so
        // steady-state secondary application never sees one here.
        switch (op->getOpType()) {
            case repl::OpTypeEnum::kContainerInsert: {
                auto parsed = repl::ContainerInsertOplogEntryO::parse(
                    o, IDLParserContext("ContainerInsertOplogEntryO"));
                const auto& maybeVal = parsed.getValue();
                s = parsed.getKey().visit(OverloadedVisitor{
                    [&]<typename KeyT>(const std::vector<KeyT>& keys) -> Status {
                        // Range write (int or bytes keys): supports a single value for all keys, an
                        // empty value for all keys, or an array of values, with one for each key.
                        // The batch commits together with the enclosing wuow.
                        if (maybeVal && maybeVal->isArrayVal()) {
                            const auto& values = maybeVal->getArrayVal();
                            uassert(13064104,
                                    "A container insert with arrays of keys and values must be of "
                                    "matching length",
                                    keys.size() == values.size());
                            for (size_t i = 0; i < keys.size(); i++) {
                                auto k = keys[i];
                                auto v = values[i];
                                auto status = cursor->insert(*ru, k, v);
                                if (!status.isOK()) {
                                    return status;
                                }
                                opObserver->onContainerInsert(opCtx, ident, k, v);
                            }
                            return Status::OK();
                        }

                        const auto valSpan = maybeVal.value_or(ContainerVal{}).data();
                        for (auto key : keys) {
                            if (auto status = cursor->insert(*ru, key, valSpan); !status.isOK()) {
                                return status;
                            }
                        }
                        for (const auto& k : keys) {
                            opObserver->onContainerInsert(opCtx, ident, k, valSpan);
                        }
                        return Status::OK();
                    },
                    [&](int64_t key) -> Status {
                        if (maybeVal && maybeVal->isArrayVal()) {
                            // Int-keyed range insert (SERVER-130643): the i-th value is written at
                            // key (base + i), so keys auto-increment.
                            const auto& values = maybeVal->getArrayVal();
                            int64_t i = 0;
                            for (const auto& v : values) {
                                auto status = cursor->insert(*ru, key + i, v);
                                if (!status.isOK()) {
                                    return status;
                                }
                                opObserver->onContainerInsert(opCtx, ident, key + i, v);
                                ++i;
                            }
                            return Status::OK();
                        }
                        // Single int-keyed insert. 'v' is optional; an absent value is empty.
                        const auto valSpan = maybeVal.value_or(ContainerVal{}).data();
                        auto status = cursor->insert(*ru, key, valSpan);
                        // Initial sync may have seeded an entry that a replayed flush from the sync
                        // source also inserts; demote the insert to an update.
                        if (status == ErrorCodes::KeyExists && allowFastCountSelfHealing &&
                            ident::isReplicatedFastCountIdent(ident)) {
                            status = cursor->update(*ru, key, valSpan);
                        }
                        if (status.isOK()) {
                            opObserver->onContainerInsert(opCtx, ident, key, valSpan);
                        }
                        return status;
                    },
                    [&](std::span<const char> key) -> Status {
                        // Single bytes-keyed insert. 'v' is optional; an absent value is empty.
                        const auto valSpan = maybeVal.value_or(ContainerVal{}).data();
                        auto status = cursor->insert(*ru, key, valSpan);
                        // Initial sync may have seeded an entry that a replayed flush from the sync
                        // source also inserts; demote the insert to an update.
                        if (status == ErrorCodes::KeyExists && allowFastCountSelfHealing &&
                            ident::isReplicatedFastCountIdent(ident)) {
                            status = cursor->update(*ru, key, valSpan);
                        }
                        if (status.isOK()) {
                            opObserver->onContainerInsert(opCtx, ident, key, valSpan);
                        }
                        return status;
                    },
                });
                break;
            }
            case repl::OpTypeEnum::kContainerUpdate: {
                auto parsed = repl::ContainerUpdateOplogEntryO::parse(
                    o, IDLParserContext("ContainerUpdateOplogEntryO"));
                const auto& val = parsed.getValue();
                s = parsed.getKey().visit(OverloadedVisitor{
                    [&]<typename KeyT>(const std::vector<KeyT>& keys) -> Status {
                        // Range write (int or bytes keys): supports a single value for all keys or
                        // an array of values, with one for each key. The batch commits together
                        // with the enclosing wuow.
                        if (val.isArrayVal()) {
                            const auto& values = val.getArrayVal();
                            uassert(13174700,
                                    "A container update with arrays of keys and values must be of "
                                    "matching length",
                                    keys.size() == values.size());
                            for (size_t i = 0; i < keys.size(); i++) {
                                auto k = keys[i];
                                auto v = values[i];
                                auto status = cursor->update(*ru, k, v);
                                if (!status.isOK()) {
                                    return status;
                                }
                                opObserver->onContainerUpdate(opCtx, ident, k, v);
                            }
                            return Status::OK();
                        }

                        const auto valSpan = val.data();
                        for (auto key : keys) {
                            if (auto status = cursor->update(*ru, key, valSpan); !status.isOK()) {
                                return status;
                            }
                        }
                        for (const auto& k : keys) {
                            opObserver->onContainerUpdate(opCtx, ident, k, valSpan);
                        }
                        return Status::OK();
                    },
                    [&](int64_t key) -> Status {
                        if (val.isArrayVal()) {
                            // Int-keyed range update: the i-th value is written at key (base + i),
                            // so keys auto-increment.
                            const auto& values = val.getArrayVal();
                            int64_t i = 0;
                            for (const auto& v : values) {
                                auto status = cursor->update(*ru, key + i, v);
                                if (!status.isOK()) {
                                    return status;
                                }
                                opObserver->onContainerUpdate(opCtx, ident, key + i, v);
                                ++i;
                            }
                            return Status::OK();
                        }
                        // Single int-keyed update.
                        const auto valSpan = val.data();
                        auto status = cursor->update(*ru, key, valSpan);
                        // Initial sync may have seeded a store that is missing an entry the sync
                        // source flushed later; promote the update to an insert.
                        if (status == ErrorCodes::NoSuchKey && allowFastCountSelfHealing &&
                            ident::isReplicatedFastCountIdent(ident)) {
                            status = cursor->insert(*ru, key, valSpan);
                        }
                        if (status.isOK()) {
                            opObserver->onContainerUpdate(opCtx, ident, key, valSpan);
                        }
                        return status;
                    },
                    [&](std::span<const char> key) -> Status {
                        const auto valSpan = val.data();
                        auto status = cursor->update(*ru, key, valSpan);
                        // Initial sync may have seeded a store that is missing an entry the sync
                        // source flushed later; promote the update to an insert.
                        if (status == ErrorCodes::NoSuchKey && allowFastCountSelfHealing &&
                            ident::isReplicatedFastCountIdent(ident)) {
                            status = cursor->insert(*ru, key, valSpan);
                        }
                        if (status.isOK()) {
                            opObserver->onContainerUpdate(opCtx, ident, key, valSpan);
                        }
                        return status;
                    },
                });
                break;
            }
            case repl::OpTypeEnum::kContainerDelete: {
                auto parsed = repl::ContainerDeleteOplogEntryO::parse(
                    o, IDLParserContext("ContainerDeleteOplogEntryO"));
                s = parsed.getKey().visit(OverloadedVisitor{
                    [&]<typename KeyT>(const std::vector<KeyT>& keys) -> Status {
                        // Int or bytes-keyed range delete: an array of keys to remove.
                        for (auto key : keys) {
                            if (auto status = cursor->remove(*ru, key); !status.isOK()) {
                                return status;
                            }
                        }
                        for (const auto& k : keys) {
                            opObserver->onContainerDelete(opCtx, ident, k);
                        }
                        return Status::OK();
                    },
                    [&](auto key) -> Status {
                        auto status = cursor->remove(*ru, key);
                        // Initial sync never seeds entries for collections already dropped on the
                        // sync source; treat the delete of the missing key as a no-op.
                        if (status == ErrorCodes::NoSuchKey && allowFastCountSelfHealing &&
                            ident::isReplicatedFastCountIdent(ident)) {
                            return Status::OK();
                        }
                        if (status.isOK()) {
                            opObserver->onContainerDelete(opCtx, ident, key);
                        }
                        return status;
                    },
                });
                break;
            }
            default:
                MONGO_UNREACHABLE;
        }

        if (!s.isOK()) {
            return s;
        }
    }

    wuow.commit();
    return Status::OK();
}

Status applyCommand_inlock(OperationContext* opCtx,
                           const ApplierOperation& op,
                           OplogApplication::Mode mode) {
    if (op->shouldLogAsDDLOperation() && !serverGlobalParams.quiet.load()) {
        LOGV2(7360110,
              "Applying DDL command oplog entry",
              "opTime"_attr = op->getOpTime(),
              "oplogEntry"_attr = redact(op->toBSONForLogging()),
              "oplogApplicationMode"_attr = OplogApplication::modeToString(mode));
    } else {
        LOGV2_DEBUG(21255,
                    3,
                    "Applying command op",
                    "oplogEntry"_attr = redact(op->toBSONForLogging()),
                    "oplogApplicationMode"_attr = OplogApplication::modeToString(mode));
    }


    // Only commands are processed here.
    invariant(op->getOpType() == OpTypeEnum::kCommand);

    // Choose opCounters based on running on standalone/primary or secondary by checking
    // whether writes are replicated.
    OpCounters* opCountersToUse =
        opCtx->writesAreReplicated() ? &globalOpCounters() : &replOpCounters();
    opCountersToUse->gotCommand();

    BSONObj o = op->getObject();

    const auto& nss = op->getNss();
    if (!nss.isValid()) {
        return {ErrorCodes::InvalidNamespace, "invalid ns: " + nss.toStringForErrorMsg()};
    }
    // The dbCheck batch might be operating on an older snapshot than what the secondary currently
    // has. Therefore, we should skip this check for dbCheck, as we know for sure it succeeded on
    // the primary, which means the collection must exist in the snapshot the dbcheck will run on.
    // Therefore, deferring the Point-in-Time (PIT) namespace existence check to dbCheck.
    if (strcmp(o.firstElementFieldName(), "dbCheck") != 0) {
        auto catalog = CollectionCatalog::get(opCtx);
        if (!catalog->lookupCollectionByNamespace(opCtx, nss) && catalog->lookupView(opCtx, nss)) {
            return {ErrorCodes::CommandNotSupportedOnView,
                    str::stream() << "applyOps not supported on view:"
                                  << nss.toStringForErrorMsg()};
        }
    }

    // The feature compatibility version in the server configuration collection cannot change during
    // initial sync. We do not attempt to parse the allowlisted ops because they do not have a
    // collection namespace. If we drop the 'admin' database we will also log a 'drop' oplog entry
    // for each collection dropped. 'applyOps' and 'commitTransaction' will try to apply each
    // individual operation, and those will be caught then if they are a problem. 'abortTransaction'
    // won't ever change the server configuration collection.
    constexpr std::array<std::string_view, 10> allowlistedOps{"dropDatabase",
                                                              "applyOps",
                                                              "dbCheck",
                                                              "commitTransaction",
                                                              "abortTransaction",
                                                              "startIndexBuild",
                                                              "commitIndexBuild",
                                                              "abortIndexBuild",
                                                              "initReplicatedFastCount",
                                                              "dropIdent"};
    if ((mode == OplogApplication::Mode::kInitialSync) &&
        (std::find(allowlistedOps.begin(), allowlistedOps.end(), o.firstElementFieldName()) ==
         allowlistedOps.end()) &&
        extractNs(nss.dbName(), o) == NamespaceString::kServerConfigurationNamespace) {
        return Status(ErrorCodes::OplogOperationUnsupported,
                      str::stream() << "Applying command to feature compatibility version "
                                       "collection not supported in initial sync: "
                                    << redact(op->toBSONForLogging()));
    }

    // Parse optime from oplog entry unless we are applying this command in standalone or on a
    // primary (replicated writes enabled).
    OpTime opTime;
    if (!opCtx->writesAreReplicated()) {
        opTime = op->getOpTime();
    }

    const bool assignCommandTimestamp = [&] {
        if (opCtx->writesAreReplicated()) {
            // We do not assign timestamps on replicated writes since they will get their oplog
            // timestamp once they are logged.
            return false;
        }

        // Don't assign commit timestamp for transaction commands.
        if (op->shouldPrepare() ||
            op->getCommandType() == OplogEntry::CommandType::kCommitTransaction ||
            op->getCommandType() == OplogEntry::CommandType::kAbortTransaction) {
            return false;
        }

        if (ReplicationCoordinator::get(opCtx)->getSettings().isReplSet()) {
            // The timestamps in the command oplog entries are always real timestamps from this
            // oplog and we should timestamp our writes with them.
            return true;
        } else {
            // Only assign timestamps on standalones during replication recovery when
            // started with 'recoverFromOplogAsStandalone'.
            return OplogApplication::inRecovering(mode);
        }
        MONGO_UNREACHABLE;
    }();
    invariant(!assignCommandTimestamp || !opTime.isNull(),
              str::stream() << "Oplog entry did not have 'ts' field when expected: "
                            << redact(op->toBSONForLogging()));

    const Timestamp writeTime = (assignCommandTimestamp ? opTime.getTimestamp() : Timestamp());

    bool done = false;
    while (!done) {
        auto opsMapIt = kOpsMap.find(o.firstElementFieldName());
        if (opsMapIt == kOpsMap.end()) {
            return Status(ErrorCodes::BadValue,
                          str::stream() << "Invalid key '" << o.firstElementFieldName()
                                        << "' found in field 'o'");
        }
        const ApplyOpMetadata& curOpToApply = opsMapIt->second;

        Status status = [&] {
            try {
                // If 'writeTime' is not null, any writes in this scope will be given 'writeTime' as
                // their timestamp at commit.
                TimestampBlock tsBlock(opCtx, writeTime);
                return curOpToApply.applyFunc(opCtx, op, mode);
            } catch (const StorageUnavailableException&) {
                // Retriable error.
                throw;
            } catch (const DBException& ex) {
                return ex.toStatus();
            }
        }();

        switch (status.code()) {
            case ErrorCodes::BackgroundOperationInProgressForDatabase: {
                invariant(mode == OplogApplication::Mode::kInitialSync);

                // Aborting an index build involves writing to the catalog. This write needs to be
                // timestamped. It will be given 'writeTime' as the commit timestamp.
                TimestampBlock tsBlock(opCtx, writeTime);
                abortIndexBuilds(
                    opCtx, op->getCommandType(), nss, "Aborting index builds during initial sync");
                LOGV2_DEBUG(4665900,
                            1,
                            "Conflicting DDL operation encountered during initial sync; "
                            "aborting index build and retrying",
                            logAttrs(nss.dbName()));
                break;
            }
            case ErrorCodes::BackgroundOperationInProgressForNamespace: {
                Command* cmd = CommandHelpers::findCommand(opCtx, o.firstElement().fieldName());
                invariant(cmd);

                auto ns = cmd->parse(opCtx,
                                     OpMsgRequestBuilder::create(
                                         auth::ValidatedTenancyScope::get(opCtx), nss.dbName(), o))
                              ->ns();

                if (mode == OplogApplication::Mode::kInitialSync) {
                    // Aborting an index build involves writing to the catalog. This write needs to
                    // be timestamped. It will be given 'writeTime' as the commit timestamp.
                    TimestampBlock tsBlock(opCtx, writeTime);
                    abortIndexBuilds(opCtx,
                                     op->getCommandType(),
                                     ns,
                                     "Aborting index builds during initial sync");
                    LOGV2_DEBUG(4665901,
                                1,
                                "Conflicting DDL operation encountered during initial sync; "
                                "aborting index build and retrying",
                                logAttrs(ns));
                } else {
                    invariant(!shard_role_details::getLocker(opCtx)->isLocked());

                    auto swUUID = op->getUuid();
                    if (!swUUID) {
                        LOGV2_ERROR(21261,
                                    "Failed command during oplog application. Expected a UUID",
                                    "command"_attr = redact(o),
                                    logAttrs(ns));
                    }

                    LOGV2_DEBUG(
                        7702500,
                        1,
                        "Waiting for index build(s) to complete on the namespace before retrying "
                        "the conflicting operation",
                        logAttrs(ns),
                        "oplogEntry"_attr = redact(op->toBSONForLogging()));

                    IndexBuildsCoordinator::get(opCtx)->awaitNoIndexBuildInProgressForCollection(
                        opCtx, swUUID.get());

                    shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
                    opCtx->checkForInterrupt();

                    LOGV2_DEBUG(
                        51775,
                        1,
                        "Acceptable error during oplog application: background operation in "
                        "progress for namespace",
                        logAttrs(ns),
                        "oplogEntry"_attr = redact(op->toBSONForLogging()));
                }

                break;
            }
            default: {
                // Even when enforcing steady state constraints, we must allow IndexNotFound as
                // an index may not have been built on a secondary when a command dropping it
                // comes in.
                //
                // We can never enforce constraints on "dropDatabase" because a database is an
                // ephemeral entity that can be created or destroyed (if no collections exist)
                // without an oplog entry.
                if ((mode == OplogApplication::Mode::kSecondary &&
                     oplogApplicationEnforcesSteadyStateConstraints.load() &&
                     status.code() != ErrorCodes::IndexNotFound &&
                     opsMapIt->first != "dropDatabase") ||
                    !curOpToApply.acceptableErrors.count(status.code())) {
                    LOGV2_ERROR(21262,
                                "Failed command during oplog application",
                                "command"_attr = redact(o),
                                logAttrs(nss.dbName()),
                                "error"_attr = status);
                    return status;
                }

                // Suppress the warning for dropDatabase + NamespaceNotFound: a database is an
                // ephemeral entity that may not exist after a restart even when a dropDatabase
                // oplog entry is still pending, so this is never a true constraint violation.
                if (mode == OplogApplication::Mode::kSecondary &&
                    status.code() != ErrorCodes::IndexNotFound &&
                    !(opsMapIt->first == "dropDatabase" &&
                      status.code() == ErrorCodes::NamespaceNotFound)) {
                    const auto& opObj = redact(op->toBSONForLogging());
                    opCountersToUse->gotAcceptableErrorInCommand();
                    logOplogConstraintViolation(
                        opCtx,
                        op->getNss(),
                        OplogConstraintViolationEnum::kAcceptableErrorInCommand,
                        "command",
                        opObj,
                        status);

                    // Even though steady state constraints are not enforced, we need to retry index
                    // builds that conflict in case the existing index build fails.
                    if (status.code() == ErrorCodes::IndexBuildAlreadyInProgress) {
                        if (MONGO_unlikely(hangAfterIndexBuildConflict.shouldFail())) {
                            LOGV2(8539001, "Hanging due to hangAfterIndexBuildConflict failpoint");
                            hangAfterIndexBuildConflict.pauseWhileSet();
                        }

                        auto deadline = Date_t::now() + Milliseconds(1000);
                        LOGV2(8539000,
                              "Waiting for existing index build to complete before retrying the "
                              "conflicting operation");
                        IndexBuildsCoordinator::get(opCtx)->waitUntilAnIndexBuildFinishes(opCtx,
                                                                                          deadline);
                        break;
                    }
                } else {
                    LOGV2_DEBUG(51776,
                                1,
                                "Acceptable error during oplog application",
                                logAttrs(nss.dbName()),
                                "error"_attr = status,
                                "oplogEntry"_attr = redact(op->toBSONForLogging()));
                }
                [[fallthrough]];
            }
            case ErrorCodes::OK:
                done = true;
                break;
        }
    }

    if (mode == OplogApplication::Mode::kSecondary) {
        // We call this function even if there was an acceptable error above (e.g., reapplying a
        // drop for an already-dropped collection). The expected replicated metadata checkpoint
        // should contain this DDL operation because the operation was applied at some point in the
        // past. If there was an unacceptable error, applyCommand_inlock() returns before we reach
        // this line and oplog application fails.
        recordDdlDelta(op);
    }

    AuthorizationManager::get(opCtx->getService())->notifyDDLOperation(opCtx, "c", nss, o, nullptr);
    return Status::OK();
}

void setNewTimestamp(ServiceContext* service, const Timestamp& newTime) {
    LocalOplogInfo::get(service)->setNewTimestamp(service, newTime);
}

void initTimestampFromOplog(OperationContext* opCtx, const NamespaceString& oplogNss) {
    DBDirectClient c(opCtx);
    static const BSONObj reverseNaturalObj = BSON("$natural" << -1);
    FindCommandRequest findCmd{oplogNss};
    findCmd.setSort(reverseNaturalObj);
    BSONObj lastOp =
        c.findOne(std::move(findCmd), ReadPreferenceSetting{ReadPreference::SecondaryPreferred});

    if (!lastOp.isEmpty()) {
        LOGV2_DEBUG(21256, 1, "replSet setting last Timestamp");
        const OpTime opTime = fassert(28696, OpTime::parseFromOplogEntry(lastOp));
        setNewTimestamp(opCtx->getServiceContext(), opTime.getTimestamp());
    }
}

void clearLocalOplogPtr(ServiceContext* service) {
    LocalOplogInfo::get(service)->resetRecordStore();
}

void acquireOplogCollectionForLogging(OperationContext* opCtx) {
    AutoGetCollection oplog(opCtx, NamespaceString::kRsOplogNamespace, MODE_IX);
    if (oplog) {
        LocalOplogInfo::get(opCtx)->setRecordStore(opCtx, oplog->getRecordStore());
    }
}

void establishOplogRecordStoreForLogging(OperationContext* opCtx, RecordStore* rs) {
    invariant(shard_role_details::getLocker(opCtx)->isW());
    invariant(rs);
    LocalOplogInfo::get(opCtx)->setRecordStore(opCtx, rs);
}

void signalOplogWaiters() {
    const auto& oplog = LocalOplogInfo::get(getGlobalServiceContext())->getRecordStore();
    if (oplog) {
        oplog->capped()->getInsertNotifier()->notifyAll();
    }
}

}  // namespace repl
}  // namespace mongo
