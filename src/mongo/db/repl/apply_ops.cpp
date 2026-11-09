/**
 *    Copyright (C) 2018-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

#include "mongo/db/repl/apply_ops.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/string_data.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/timestamp.h"
#include "mongo/crypto/oplog_key_entry_handler.h"
#include "mongo/db/auth/action_set.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_checks.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/profile_settings.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/db_raii.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/namespace_string_util.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {
namespace repl {

constexpr StringData ApplyOps::kOplogApplicationModeFieldName;

namespace {

// If enabled, causes loop in _applyOps() to hang after applying current operation.
MONGO_FAIL_POINT_DEFINE(applyOpsPauseBetweenOperations);

}  // namespace

namespace detail {

namespace {

// Returns whether 'authSession' is authorized to take 'action' on 'nss'. Unlike calling
// AuthorizationSession::isAuthorizedForActionsOnNamespace directly, this also requires the implicit
// privilege of a restricted namespace (see authorization_checks.h), so that a coarser grant -- for
// instance write access to the 'config' database -- is not sufficient to reach such a namespace.
bool isAuthorizedForActionsOnNamespace(AuthorizationSession* authSession,
                                       const NamespaceString& nss,
                                       ActionType action) {
    PrivilegeVector privileges{
        Privilege(ResourcePattern::forExactNamespace(nss), ActionSet{action})};
    auth::addImplicitPrivilegesForRestrictedNamespaces(&privileges);
    return authSession->isAuthorizedForPrivileges(privileges);
}

}  // namespace

// The DDL command ops whose applyOps execution resolves the target collection from the op's UUID
// rather than from the collection named in the command body.
constexpr std::array kUUIDTargetedDDLCommands{
    OplogEntry::CommandType::kDrop,
    OplogEntry::CommandType::kDropIndexes,
    OplogEntry::CommandType::kCollMod,
    OplogEntry::CommandType::kRenameCollection,
};

bool isAuthorizedForUUIDTargetedCommand(AuthorizationSession* authSession,
                                        OplogEntry::CommandType cmdType,
                                        const NamespaceString& nss) {
    if (!authSession) {
        return true;
    }
    switch (cmdType) {
        case OplogEntry::CommandType::kDrop:
            return isAuthorizedForActionsOnNamespace(authSession, nss, ActionType::dropCollection);
        case OplogEntry::CommandType::kDropIndexes:
            return isAuthorizedForActionsOnNamespace(authSession, nss, ActionType::dropIndex);
        case OplogEntry::CommandType::kCollMod:
            return isAuthorizedForActionsOnNamespace(authSession, nss, ActionType::collMod);
        case OplogEntry::CommandType::kRenameCollection: {
            // Mirror the source-side requirements of renameCollection authorization: the caller
            // must be able to read the source and either drop it (cross-database rename) or rename
            // within its database.
            const bool canReadSource =
                isAuthorizedForActionsOnNamespace(authSession, nss, ActionType::find);
            const bool canDropSource =
                isAuthorizedForActionsOnNamespace(authSession, nss, ActionType::dropCollection);
            const bool canRenameInDb = authSession->isAuthorizedForActionsOnResource(
                ResourcePattern::forDatabaseName(nss.dbName()), ActionType::renameCollectionSameDB);
            return canReadSource && (canDropSource || canRenameInDb);
        }
        default:
            return true;
    }
}

void checkAuthForUUIDTargetedCommand(OperationContext* opCtx, const OplogEntry& entry) {
    const auto cmdType = entry.getCommandType();
    if (!entry.getUuid() ||
        !std::any_of(kUUIDTargetedDDLCommands.begin(),
                     kUUIDTargetedDDLCommands.end(),
                     [&](auto command) { return command == cmdType; })) {
        return;
    }

    const auto nssFromUUID =
        CollectionCatalog::get(opCtx)->lookupNSSByUUID(opCtx, *entry.getUuid());
    if (!nssFromUUID) {
        return;
    }

    auto* authSession = AuthorizationSession::get(opCtx->getClient());
    uassert(ErrorCodes::Unauthorized,
            fmt::format("not authorized to run '{}' against the collection '{}' that the applyOps "
                        "ui '{}' resolves to",
                        entry.getObject().firstElement().fieldNameStringData(),
                        nssFromUUID->toStringForErrorMsg(),
                        entry.getUuid()->toString()),
            isAuthorizedForUUIDTargetedCommand(authSession, cmdType, *nssFromUUID));
}

void checkRenameDropTargetUUID(OperationContext* opCtx, const OplogEntry& entry) {
    if (entry.getCommandType() != OplogEntry::CommandType::kRenameCollection) {
        return;
    }
    const auto& cmd = entry.getObject();
    const auto dropTargetElt = cmd["dropTarget"];
    // A boolean 'dropTarget' only ever affects the collection at 'to', which the renameCollection
    // authorization check run on this op already requires 'dropCollection' on. Only a UUID can
    // name a different collection, so that is the only case left to check.
    if (dropTargetElt.type() != BSONType::binData) {
        return;
    }

    const auto uuidToDrop = uassertStatusOK(UUID::parse(dropTargetElt));
    // A superuser applyOps batch skips the per-op renameCollection parse that would validate 'to'.
    const auto toElt = cmd["to"];
    uassert(ErrorCodes::TypeMismatch,
            "renameCollection 'to' must be a string",
            toElt.type() == BSONType::string);
    const auto targetNss = NamespaceStringUtil::deserialize(
        entry.getTid(), toElt.valueStringData(), SerializationContext::stateDefault());
    const auto nssFromUUID = CollectionCatalog::get(opCtx)->lookupNSSByUUID(opCtx, uuidToDrop);
    uassert(ErrorCodes::InvalidOptions,
            fmt::format("renameCollection dropTarget UUID '{}' does not name the rename target "
                        "'{}'",
                        uuidToDrop.toString(),
                        targetNss.toStringForErrorMsg()),
            !nssFromUUID || *nssFromUUID == targetNss);
}

}  // namespace detail

namespace {

Status _applyOps(OperationContext* opCtx,
                 const ApplyOpsCommandInfo& info,
                 const DatabaseName& dbName,
                 repl::OplogApplication::Mode oplogApplicationMode,
                 BSONObjBuilder* result,
                 int* numApplied,
                 BSONArrayBuilder* opsBuilder) {
    const auto& ops = info.getOperations();
    // apply
    *numApplied = 0;
    int errors = 0;

    BSONArrayBuilder ab;
    // Apply each op in the given 'applyOps' command object.
    for (const auto& opObj : ops) {
        // Ignore 'n' operations.
        const char* opType = opObj.getStringField("op").data();
        if (*opType == 'n')
            continue;

        // opObj["ns"] contains a tenantId prefixed namespace if there is tenancy.
        const NamespaceString nss(NamespaceStringUtil::deserialize(
            dbName.tenantId(), opObj["ns"].String(), SerializationContext::stateDefault()));

        if (*opType != 'c' && !nss.isValid())
            return {ErrorCodes::InvalidNamespace, "invalid ns: " + nss.toStringForErrorMsg()};

        Status status = Status::OK();

        try {
            status = writeConflictRetryWithLimit(
                opCtx,
                "applyOps",
                nss,
                [opCtx, nss, opObj, opType, oplogApplicationMode, &info, &dbName] {
                    BSONObjBuilder builder;
                    builder.appendElements(opObj);
                    if (!builder.hasField(OplogEntry::kTimestampFieldName)) {
                        builder.append(OplogEntry::kTimestampFieldName, Timestamp());
                    }
                    if (!builder.hasField(OplogEntry::kWallClockTimeFieldName)) {
                        builder.append(OplogEntry::kWallClockTimeFieldName, Date_t());
                    }
                    auto entry = uassertStatusOK(OplogEntry::parse(builder.done()));

                    // VersionContext fixes a FCV snapshot over the opCtx, making FCV-gated feature
                    // flags checks in secondaries behave as they did on the primary, thus ensuring
                    // correct application even if the FCV changed due to a concurrent setFCV.
                    boost::optional<VersionContext::ScopedSetDecoration> scopedVersionContext;
                    if (entry.getVersionContext()) {
                        scopedVersionContext.emplace(opCtx, *entry.getVersionContext());
                    }

                    switch (entry.getOpType()) {
                        case OpTypeEnum::kContainerInsert:
                        case OpTypeEnum::kContainerDelete: {
                            // Container ops (ci/cd) are internal-only. A direct applyOps invocation
                            // may still run them when the primary-driven-index-builds feature flag
                            // is enabled. Every other oplogApplicationMode is client-controlled and
                            // must not be trusted to indicate real oplog application, so it is only
                            // permitted when opCtx->writesAreReplicated() is false, i.e. this is
                            // genuinely not a user-issued applyOps.
                            if (oplogApplicationMode == OplogApplication::Mode::kApplyOpsCmd) {
                                const auto fcv =
                                    serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
                                uassert(
                                    ErrorCodes::InvalidOptions,
                                    "Container ops are not enabled",
                                    fcv.isVersionInitialized() &&
                                        ::mongo::feature_flags::gFeatureFlagPrimaryDrivenIndexBuilds
                                            .isEnabled(VersionContext::getDecoration(opCtx), fcv));
                            } else {
                                uassert(ErrorCodes::InvalidOptions,
                                        "Container ops are not enabled",
                                        !opCtx->writesAreReplicated());
                            }
                            auto coll = acquireCollection(opCtx,
                                                          {nss,
                                                           PlacementConcern::kPretendUnsharded,
                                                           ReadConcernArgs::get(opCtx),
                                                           AcquisitionPrerequisites::kWrite},
                                                          MODE_IX);
                            uassertStatusOK(applyContainerOperation_inlock(
                                opCtx, ApplierOperation{&entry}, oplogApplicationMode));
                            return Status::OK();
                        }
                        case OpTypeEnum::kCommand: {
                            if (entry.getCommandType() == OplogEntry::CommandType::kDropDatabase) {
                                invariant(info.getOperations().size() == 1,
                                          "dropDatabase in applyOps must be the only entry");
                                // This method is explicitly called without locks in spite of the
                                // _inlock suffix. dropDatabase cannot hold any locks for execution
                                // of the operation due to potential replication waits.
                                uassertStatusOK(applyCommand_inlock(
                                    opCtx, ApplierOperation{&entry}, oplogApplicationMode));
                                return Status::OK();
                            }
                            invariant(shard_role_details::getLocker(opCtx)->isW());
                            if (entry.getCommandType() == OplogEntry::CommandType::kCreate) {
                                // Allow apply ops for a create oplog entry to create the collection
                                // locally. This will bypass sharding, but we expect that users
                                // running applyOps know what they are doing and will handle this.
                                const auto& ns = OplogApplication::extractNsFromCmd(
                                    entry.getNss().dbName(), entry.getObject());
                                OperationShardingState::ScopedAllowImplicitCollectionCreate_UNSAFE
                                    allowCreate(opCtx, ns);
                                uassertStatusOK(applyCommand_inlock(
                                    opCtx, ApplierOperation{&entry}, oplogApplicationMode));
                                return Status::OK();
                            }

                            detail::checkAuthForUUIDTargetedCommand(opCtx, entry);
                            detail::checkRenameDropTargetUUID(opCtx, entry);
                            uassertStatusOK(applyCommand_inlock(
                                opCtx, ApplierOperation{&entry}, oplogApplicationMode));
                            return Status::OK();
                        }
                        case OpTypeEnum::kInsert:
                        case OpTypeEnum::kUpdate:
                        case OpTypeEnum::kDelete: {
                            // If the namespace and uuid passed into applyOps point to different
                            // namespaces, throw an error.
                            auto catalog = CollectionCatalog::get(opCtx);
                            if (opObj.hasField("ui")) {
                                auto uuid = UUID::parse(opObj["ui"]).getValue();
                                auto nssFromUuid = catalog->lookupNSSByUUID(opCtx, uuid);
                                if (nssFromUuid != nss) {
                                    return Status{ErrorCodes::Error(3318200),
                                                  str::stream()
                                                      << "Namespace '" << nss.toStringForErrorMsg()
                                                      << "' and UUID '" << uuid.toString()
                                                      << "' point to different collections"};
                                }
                            }

                            auto collection = acquireCollection(
                                opCtx,
                                CollectionAcquisitionRequest(nss,
                                                             PlacementConcern::kPretendUnsharded,
                                                             repl::ReadConcernArgs::get(opCtx),
                                                             AcquisitionPrerequisites::kWrite),
                                fixLockModeForSystemDotViewsChanges(nss, MODE_IX));
                            if (!collection.exists()) {
                                // For idempotency reasons, return success on delete operations.
                                if (entry.getOpType() == OpTypeEnum::kDelete) {
                                    return Status::OK();
                                }
                                uasserted(ErrorCodes::NamespaceNotFound,
                                          str::stream()
                                              << "cannot apply insert or update operation on a "
                                                 "non-existent namespace "
                                              << nss.toStringForErrorMsg() << ": "
                                              << mongo::redact(opObj));
                            }
                            AutoStatsTracker statsTracker(
                                opCtx,
                                nss,
                                Top::LockType::WriteLocked,
                                AutoStatsTracker::LogMode::kUpdateTopAndCurOp,
                                DatabaseProfileSettings::get(opCtx->getServiceContext())
                                    .getDatabaseProfileLevel(nss.dbName()));

                            // We return the status rather than merely aborting so failure of CRUD
                            // ops doesn't stop the applyOps from trying to process the rest of the
                            // ops.  This is to leave the door open to parallelizing CRUD op
                            // application in the future.
                            const bool isDataConsistent = true;
                            return repl::applyOperation_inlock(opCtx,
                                                               collection,
                                                               ApplierOperation{&entry},
                                                               false, /* alwaysUpsert */
                                                               oplogApplicationMode,
                                                               isDataConsistent);
                        }
                        case OpTypeEnum::kNoop: {
                            return Status::OK();
                        }
                        case OpTypeEnum::kKeyMaterial: {
                            auto handler = OplogKeyEntryHandler::get(opCtx->getServiceContext());
                            return handler->applyOplogEntry(opCtx, entry);
                        }
                    }
                    MONGO_UNREACHABLE;
                },
                oplogApplicationMode == repl::OplogApplication::Mode::kSecondary);
        } catch (const DBException& ex) {
            ab.append(false);
            result->append("applied", ++(*numApplied));
            result->append("code", ex.code());
            result->append("codeName", ErrorCodes::errorString(ex.code()));
            result->append("errmsg", ex.what());
            result->append("results", ab.arr());
            return ex.toStatus();
        }

        ab.append(status.isOK());
        if (!status.isOK()) {
            LOGV2(21064, "applyOps error applying", "error"_attr = status);
            errors++;
        }

        (*numApplied)++;

        if (MONGO_unlikely(applyOpsPauseBetweenOperations.shouldFail())) {
            applyOpsPauseBetweenOperations.pauseWhileSet();
        }
    }

    result->append("applied", *numApplied);
    result->append("results", ab.arr());

    if (errors != 0) {
        return Status(ErrorCodes::UnknownError, "applyOps had one or more errors applying ops");
    }

    return Status::OK();
}

}  // namespace

Status applyApplyOpsOplogEntry(OperationContext* opCtx,
                               const OplogEntry& entry,
                               repl::OplogApplication::Mode oplogApplicationMode) {
    invariant(!entry.shouldPrepare());
    BSONObjBuilder resultWeDontCareAbout;
    return applyOps(opCtx,
                    entry.getNss().dbName(),
                    entry.getObject(),
                    oplogApplicationMode,
                    &resultWeDontCareAbout);
}

Status applyOps(OperationContext* opCtx,
                const DatabaseName& dbName,
                const BSONObj& applyOpCmd,
                repl::OplogApplication::Mode oplogApplicationMode,
                BSONObjBuilder* result) {
    auto info = ApplyOpsCommandInfo::parse(applyOpCmd);

    int numApplied = 0;

    boost::optional<Lock::GlobalWrite> globalWriteLock;
    boost::optional<Lock::DBLock> dbWriteLock;

    uassert(
        ErrorCodes::BadValue, "applyOps command can't have 'prepare' field", !info.getPrepare());
    uassert(31056, "applyOps command can't have 'partialTxn' field.", !info.getPartialTxn());
    uassert(31240, "applyOps command can't have 'count' field.", !info.getCount());

    if (info.areOpsCrudOnly()) {
        dbWriteLock.emplace(opCtx, dbName, MODE_IX);
    } else {
        globalWriteLock.emplace(opCtx);
    }

    auto replCoord = repl::ReplicationCoordinator::get(opCtx);
    bool userInitiatedWritesAndNotPrimary =
        opCtx->writesAreReplicated() && !replCoord->canAcceptWritesForDatabase(opCtx, dbName);

    if (userInitiatedWritesAndNotPrimary)
        return Status(ErrorCodes::NotWritablePrimary,
                      str::stream() << "Not primary while applying ops to database "
                                    << dbName.toStringForErrorMsg());

    LOGV2_DEBUG(5854600,
                2,
                "applyOps command",
                "dbName"_attr = redact(toStringForLogging(dbName)),
                "cmd"_attr = redact(applyOpCmd));

    auto hasDropDatabase = std::any_of(
        info.getOperations().begin(), info.getOperations().end(), [](const BSONObj& op) {
            return op.getStringField("op") == "c" &&
                parseCommandType(op.getObjectField("o")) == OplogEntry::CommandType::kDropDatabase;
        });
    if (hasDropDatabase) {
        // Normally the contract for applyOps is to hold a global exclusive lock during
        // application of ops. However, dropDatabase must specially not hold locks because it
        // may need to await replication internally during application. Additionally, since
        // dropDatabase is abnormal in locking behavior, applyOps is only allowed to apply a
        // dropDatabase op singly, not in combination with additional ops.
        uassert(6275900,
                "dropDatabase in an applyOps must be the only entry",
                info.getOperations().size() == 1);
        globalWriteLock.reset();
    }
    return _applyOps(
        opCtx, info, dbName, oplogApplicationMode, result, &numApplied, nullptr /* opsBuilder */);
}

}  // namespace repl
}  // namespace mongo
