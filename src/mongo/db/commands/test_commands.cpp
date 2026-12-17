// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/commands/test_commands.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/init.h"  // IWYU pragma: keep
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/collection_crud/capped_collection_maintenance.h"
#include "mongo/db/collection_crud/capped_utils.h"
#include "mongo/db/commands.h"
#include "mongo/db/database_name.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/feature_flag_test_gen.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/profile_settings.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/query/plan_executor.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/write_ops/insert.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/intent_registry.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/database.h"
#include "mongo/db/shard_role/shard_catalog/db_raii.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/record_data.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <memory>
#include <ostream>
#include <string>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {
namespace {

const std::string kTestingDurableHistoryPinName = "_testing";

using repl::UnreplicatedWritesBlock;
using std::string;
using std::stringstream;

/**
 * The commands in this file are for testing only, not for general use.
 * For more on this topic and how to enable these commands, see docs/test_commands.md.
 */

class GodInsert : public BasicCommand {
public:
    GodInsert() : BasicCommand("godinsert") {}
    bool adminOnly() const override {
        return false;
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return true;
    }

    // No auth needed because it only works when enabled via command line.
    Status checkAuthForOperation(OperationContext*,
                                 const DatabaseName&,
                                 const BSONObj&) const override {
        return Status::OK();
    }

    bool requiresAuthzChecks() const override {
        return false;
    }


    std::string help() const override {
        return "internal. for testing only.";
    }

    bool run(OperationContext* opCtx,
             const DatabaseName& dbName,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {
        const NamespaceString nss(CommandHelpers::parseNsCollectionRequired(dbName, cmdObj));
        LOGV2(20505, "Test-only command 'godinsert' invoked", "collection"_attr = nss.coll());
        BSONObj obj = cmdObj["obj"].embeddedObjectUserCheck();

        // The insert below runs under an UnreplicatedWritesBlock, so no oplog entry is logged and
        // nothing supplies a commit timestamp, even though the target collection is replicated.
        shard_role_details::allowOneUntimestampedWrite(opCtx);

        AutoGetDb autodb(
            opCtx,
            dbName,
            MODE_X,
            boost::none,
            Date_t::max(),
            Lock::DBLockSkipOptions{
                false, false, false, rss::consensus::IntentRegistry::Intent::LocalWrite});
        Database* db = autodb.ensureDbExists(opCtx);

        AutoStatsTracker statsTracker(opCtx,
                                      nss,
                                      Top::LockType::WriteLocked,
                                      AutoStatsTracker::LogMode::kUpdateTopAndCurOp,
                                      DatabaseProfileSettings::get(opCtx->getServiceContext())
                                          .getDatabaseProfileLevel(dbName));

        // GodInsert is a test only command that can execute inserts on secondary nodes and uses an
        // unreplicated writes block.
        auto collection =
            acquireCollection(opCtx,
                              CollectionAcquisitionRequest::fromOpCtx(
                                  opCtx, nss, AcquisitionPrerequisites::kUnreplicatedWrite),
                              MODE_IX);

        WriteUnitOfWork wunit(opCtx);
        UnreplicatedWritesBlock unreplicatedWritesBlock(opCtx);
        if (!collection.exists()) {
            ScopedLocalCatalogWriteFence scopedLocalCatalogWriteFence(opCtx, &collection);
            db->createCollection(opCtx, nss);
        }
        uassert(
            ErrorCodes::CannotCreateCollection, "could not create collection", collection.exists());

        Status status = Helpers::insert(opCtx, collection.getCollectionPtr(), obj);
        if (status.isOK()) {
            wunit.commit();
        }
        uassertStatusOK(status);
        return true;
    }
};

MONGO_REGISTER_COMMAND(GodInsert).testOnly().forShard();


class DurableHistoryReplicatedTestCmd : public BasicCommand {
public:
    DurableHistoryReplicatedTestCmd() : BasicCommand("pinHistoryReplicated") {}

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kNever;
    }

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return true;
    }

    bool adminOnly() const override {
        return true;
    }

    bool requiresAuth() const override {
        return false;
    }

    // No auth needed because it only works when enabled via command line.
    Status checkAuthForOperation(OperationContext*,
                                 const DatabaseName&,
                                 const BSONObj&) const override {
        return Status::OK();
    }

    bool requiresAuthzChecks() const override {
        return false;
    }

    std::string help() const override {
        return "pins the oldest timestamp";
    }

    bool run(OperationContext* opCtx,
             const DatabaseName& dbName,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {
        const Timestamp requestedPinTs = cmdObj.firstElement().timestamp();
        const bool round = cmdObj["round"].booleanSafe();

        AutoGetDb autoDb(opCtx, NamespaceString::kDurableHistoryTestNamespace.dbName(), MODE_IX);
        Lock::CollectionLock collLock(
            opCtx, NamespaceString::kDurableHistoryTestNamespace, MODE_IX);
        if (!CollectionCatalog::get(opCtx)->lookupCollectionByNamespace(
                opCtx,
                NamespaceString::kDurableHistoryTestNamespace)) {  // someone else may have beat us
                                                                   // to it.
            uassertStatusOK(
                userAllowedCreateNS(opCtx, NamespaceString::kDurableHistoryTestNamespace));
            WriteUnitOfWork wuow(opCtx);
            CollectionOptions defaultCollectionOptions;
            auto db = autoDb.ensureDbExists(opCtx);
            uassertStatusOK(db->userCreateNS(
                opCtx, NamespaceString::kDurableHistoryTestNamespace, defaultCollectionOptions));
            wuow.commit();
        }

        const auto collection = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx,
                static_cast<const NamespaceString&>(NamespaceString::kDurableHistoryTestNamespace),
                AcquisitionPrerequisites::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow(opCtx);

        // Note, this write will replicate to secondaries, but a secondary will not in-turn pin
        // the oldest timestamp. The write otherwise must be timestamped in a storage engine
        // table with logging disabled. This is to test that rolling back the written document
        // also results in the pin being lifted.
        Timestamp pinTs =
            uassertStatusOK(opCtx->getServiceContext()->getStorageEngine()->pinOldestTimestamp(
                *shard_role_details::getRecoveryUnit(opCtx),
                kTestingDurableHistoryPinName,
                requestedPinTs,
                round));

        uassertStatusOK(
            Helpers::insert(opCtx,
                            collection.getCollectionPtr(),
                            fixDocumentForInsert(opCtx, BSON("pinTs" << pinTs)).getValue()));
        wuow.commit();

        result.append("requestedPinTs", requestedPinTs);
        result.append("pinTs", pinTs);
        return true;
    }
};

MONGO_REGISTER_COMMAND(DurableHistoryReplicatedTestCmd).testOnly().forShard();


// TODO SERVER-110189: Make testing this command resilient to releases or update the name of this
// command.
class CommandFeatureFlaggedOnLatestFCVTestCmd91 : public BasicCommand {
public:
    CommandFeatureFlaggedOnLatestFCVTestCmd91()
        : BasicCommand("testCommandFeatureFlaggedOnLatestFCV91") {}

    bool adminOnly() const override {
        return false;
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return true;
    }

    // No auth needed because it only works when enabled via command line.
    Status checkAuthForOperation(OperationContext*,
                                 const DatabaseName&,
                                 const BSONObj&) const override {
        return Status::OK();
    }

    bool requiresAuthzChecks() const override {
        return false;
    }

    std::string help() const override {
        return "internal. for testing only.";
    }

    bool run(OperationContext* opCtx,
             const DatabaseName& dbName,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {
        LOGV2(10044800, "Test-only command 'testCommandFeatureFlaggedOnLatestFCV91' invoked");
        return true;
    }
};

MONGO_REGISTER_COMMAND(CommandFeatureFlaggedOnLatestFCVTestCmd91)
    .testOnly()
    .requiresFeatureFlag(feature_flags::gFeatureFlagBlender)
    .forShard();


class FailInvariantTestCmd : public BasicCommand {
public:
    FailInvariantTestCmd() : BasicCommand("failInvariant") {}

    bool adminOnly() const override {
        return true;
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return false;
    }

    Status checkAuthForOperation(OperationContext*,
                                 const DatabaseName&,
                                 const BSONObj&) const override {
        return Status::OK();
    }

    bool requiresAuthzChecks() const override {
        return false;
    }

    std::string help() const override {
        return "internal. for testing only.";
    }

    bool run(OperationContext* opCtx,
             const DatabaseName& dbName,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {
        LOGV2(13420200, "Test-only command 'failInvariant' invoked");
#include "mongo/util/false_invariant.inl"
        uasserted(ErrorCodes::CommandFailed, "Invariant did not fail");
    }
};

MONGO_REGISTER_COMMAND(FailInvariantTestCmd).testOnly().forShard();

}  // namespace

std::string TestingDurableHistoryPin::getName() {
    return kTestingDurableHistoryPinName;
}

boost::optional<Timestamp> TestingDurableHistoryPin::calculatePin(OperationContext* opCtx) {
    const auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest(NamespaceString::kDurableHistoryTestNamespace,
                                     PlacementConcern::kPretendUnsharded,
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kRead),
        MODE_IS);
    if (!coll.exists()) {
        return boost::none;
    }

    Timestamp ret = Timestamp::max();
    auto cursor = coll.getCollectionPtr()->getCursor(opCtx);
    for (auto doc = cursor->next(); doc; doc = cursor->next()) {
        const BSONObj obj = doc.value().data.toBson();
        const Timestamp ts = obj["pinTs"].timestamp();
        ret = std::min(ret, ts);
    }

    if (ret == Timestamp::min()) {
        return boost::none;
    }

    return ret;
}

/**
 * Generates a description of the persistence provider capabilities of this node (based on the
 * information exposed by the PersistenceProvider).
 */
class PersistenceProviderPropertiesTestCmd : public BasicCommand {
public:
    PersistenceProviderPropertiesTestCmd() : BasicCommand("persistenceProviderProperties") {}

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return false;
    }

    bool adminOnly() const override {
        return true;
    }

    bool requiresAuth() const override {
        return false;
    }

    // No auth needed because it only works when enabled via command line.
    Status checkAuthForOperation(OperationContext*,
                                 const DatabaseName&,
                                 const BSONObj&) const override {
        return Status::OK();
    }

    bool requiresAuthzChecks() const override {
        return false;
    }

    bool maintenanceOk() const override {
        return true;
    }

    std::string help() const override {
        return "returns the list of features a persistence provider may support and whether this "
               "mongod's provider supports the feature";
    }

    bool run(OperationContext* opCtx,
             const DatabaseName& dbName,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {

        const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();

#define BUILD_DESCRIPTOR_FOR_BOOL_CAPABILITIES(BOOL_FIELD_BUILDER_FN)            \
    BOOL_FIELD_BUILDER_FN(mustUsePrimaryDrivenIndexBuilds)                       \
    BOOL_FIELD_BUILDER_FN(mustUseContainerWrites)                                \
    BOOL_FIELD_BUILDER_FN(shouldAvoidDuplicateCheckpoints)                       \
    BOOL_FIELD_BUILDER_FN(shouldDelayDataAccessDuringStartup)                    \
    BOOL_FIELD_BUILDER_FN(shouldDisableTransactionUpdateCoalescing)              \
    BOOL_FIELD_BUILDER_FN(shouldStepDownForShutdown)                             \
    BOOL_FIELD_BUILDER_FN(usesSchemaEpochs)                                      \
    BOOL_FIELD_BUILDER_FN(shouldUseClusteredCollectionOplogFastPath)             \
    BOOL_FIELD_BUILDER_FN(shouldUseOplogWritesForFlowControlSampling)            \
    BOOL_FIELD_BUILDER_FN(shouldUseReplicatedCatalogIdentifiers)                 \
    BOOL_FIELD_BUILDER_FN(shouldUseReplicatedFastCount)                          \
    BOOL_FIELD_BUILDER_FN(shouldUseReplicatedRecordIds)                          \
    BOOL_FIELD_BUILDER_FN(shouldUseReplicatedTruncates)                          \
    BOOL_FIELD_BUILDER_FN(supportsCompaction)                                    \
    BOOL_FIELD_BUILDER_FN(supportsCrossShardTransactions)                        \
    BOOL_FIELD_BUILDER_FN(supportsCursorReuseForExpressPathQueries)              \
    BOOL_FIELD_BUILDER_FN(supportsFilesystemBackup)                              \
    BOOL_FIELD_BUILDER_FN(supportsFindAndModifyImageCollection)                  \
    BOOL_FIELD_BUILDER_FN(supportsLocalCollections)                              \
    BOOL_FIELD_BUILDER_FN(supportsPersistentOplogCapMaintainerThread)            \
    BOOL_FIELD_BUILDER_FN(supportsAsyncOplogMarkerGeneration)                    \
    BOOL_FIELD_BUILDER_FN(supportsOplogSampling)                                 \
    BOOL_FIELD_BUILDER_FN(supportsOplogScanning)                                 \
    BOOL_FIELD_BUILDER_FN(supportsPreservingPreparedTxnInPreciseCheckpoints)     \
    BOOL_FIELD_BUILDER_FN(supportsTableLogging)                                  \
    BOOL_FIELD_BUILDER_FN(supportsUnstableCheckpoints)                           \
    BOOL_FIELD_BUILDER_FN(supportsVersionCursor)                                 \
    BOOL_FIELD_BUILDER_FN(supportsWaitLastStableRecoveryTimestampForReadConcern) \
    BOOL_FIELD_BUILDER_FN(supportsColdCollections)

        // For each method listed in PERSISTENCE_PROVIDER_BOOL_CAPABILITIES, call the method and
        // append the result with the method name.
#define ADD_BOOL_FIELD(fieldName) result.append(#fieldName, provider.fieldName());
        BUILD_DESCRIPTOR_FOR_BOOL_CAPABILITIES(ADD_BOOL_FIELD);

        // Enumerate ReadConcern level support.
        // e.g.
        // "supportsReadConcernLevel" : {
        //     "local"        : true,
        //     "majority"     : true,
        //     "available"    : true,
        //     "linearizable" : false,
        //     "snapshot"     : true
        // }
        constexpr repl::ReadConcernLevel kAllReadConcernLevels[] = {
            repl::ReadConcernLevel::kLocalReadConcern,
            repl::ReadConcernLevel::kMajorityReadConcern,
            repl::ReadConcernLevel::kAvailableReadConcern,
            repl::ReadConcernLevel::kLinearizableReadConcern,
            repl::ReadConcernLevel::kSnapshotReadConcern,
        };
        {
            BSONObjBuilder rcSubObj(result.subobjStart("supportsReadConcernLevel"));
            for (auto level : kAllReadConcernLevels) {
                rcSubObj.append(repl::readConcernLevels::toString(level),
                                provider.supportsReadConcernLevel(level));
            }
        }

        return true;
    }
};

MONGO_REGISTER_COMMAND(PersistenceProviderPropertiesTestCmd).testOnly().forShard();

}  // namespace mongo
