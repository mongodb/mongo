// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/util/bson_extract.h"
#include "mongo/db/auth/authorization_session.h"  // IWYU pragma: keep
#include "mongo/db/commands.h"
#include "mongo/db/commands/oplog_application_checks.h"
#include "mongo/db/database_name.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/apply_ops.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/shard_catalog/document_validation.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/storage/storage_engine_init.h"
#include "mongo/db/versioning_protocol/stale_exception.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <cstddef>
#include <stack>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace repl {
using namespace std::literals::string_view_literals;

bool checkCOperationType(const BSONObj& opObj, const std::string_view opName) {
    BSONElement opTypeElem = opObj["op"];
    checkBSONType(BSONType::string, opTypeElem);
    const std::string_view opType = opTypeElem.checkAndGetStringData();

    if (opType == "c"sv) {
        BSONElement oElem = opObj["o"];
        checkBSONType(BSONType::object, oElem);
        BSONObj o = oElem.Obj();

        if (o.firstElement().fieldNameStringData() == opName) {
            return true;
        }
    }
    return false;
}

namespace {

void validateCreateStorageOptions(OperationContext* opCtx, const BSONObj& createCommand) {
    auto service = opCtx->getServiceContext();
    auto validateIndexStorageEngine = [&](const BSONObj& obj) {
        for (const auto& elem : obj) {
            if (elem.fieldNameStringData() == "storageEngine" && elem.type() == BSONType::object) {
                uassertStatusOK(validateUserIndexStorageOptions(service, elem.Obj()));
            }
        }
    };
    for (const auto& elem : createCommand) {
        if (elem.type() != BSONType::object) {
            continue;
        }
        const auto name = elem.fieldNameStringData();
        if (name == "storageEngine") {
            uassertStatusOK(validateUserCollectionStorageOptions(service, elem.Obj()));
        } else if (name == "indexOptionDefaults" || name == "idIndex") {
            validateIndexStorageEngine(elem.Obj());
        }
    }
}

void validateApplyOpsStorageOptions(OperationContext* opCtx, const BSONObj& applyOpsCommand) {
    for (const auto& op : applyOpsCommand.firstElement().Array()) {
        const BSONObj opObj = op.Obj();
        if (opObj["op"].valueStringDataSafe() != "c") {
            continue;
        }
        const BSONObj o = opObj["o"].Obj();
        if (o.firstElementFieldNameStringData() == "create") {
            validateCreateStorageOptions(opCtx, o);
        } else if (o.firstElementFieldNameStringData() == "applyOps") {
            validateApplyOpsStorageOptions(opCtx, o);
        }
    }
}

}  // namespace

/**
 * Returns kNeedsSuperuser, if the provided applyOps command contains an empty applyOps command or
 * createCollection/renameCollection commands are mixed in applyOps batch.
 *
 * Returns kNeedForceAndUseUUID if an operation contains a UUID, and will create a collection with
 * the user-specified UUID.
 *
 * Returns kNeedsUseUUID if the operation contains a UUID.
 *
 * Returns kOk if no conditions which must be specially handled are detected.
 *
 * May throw exceptions if the input is malformed.
 */
OplogApplicationValidity validateApplyOpsCommand(OperationContext* opCtx, const BSONObj& cmdObj) {

    const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
    uassert(ErrorCodes::CommandNotSupported,
            str::stream() << "applyOps command is not supported in this storage mode: "
                          << provider.name(),
            provider.supportsApplyOpsCommand() || getTestCommandsEnabled());


    const size_t maxApplyOpsDepth = 10;
    std::stack<std::pair<size_t, BSONObj>> toCheck;

    auto operationContainsUUID = [](const BSONObj& opObj) {
        auto anyTopLevelElementIsUUID = [](const BSONObj& opObj) {
            for (const BSONElement& opElement : opObj) {
                if (opElement.type() == BSONType::binData &&
                    opElement.binDataType() == BinDataType::newUUID) {
                    return true;
                }
            }
            return false;
        };
        if (anyTopLevelElementIsUUID(opObj)) {
            return true;
        }

        BSONElement opTypeElem = opObj["op"];
        checkBSONType(BSONType::string, opTypeElem);
        const std::string_view opType = opTypeElem.checkAndGetStringData();

        if (opType == "c"sv) {
            BSONElement oElem = opObj["o"];
            checkBSONType(BSONType::object, oElem);
            BSONObj o = oElem.Obj();

            if (anyTopLevelElementIsUUID(o)) {
                return true;
            }
        }

        return false;
    };

    OplogApplicationValidity ret = OplogApplicationValidity::kOk;
    auto demandAuthorization = [&ret](OplogApplicationValidity oplogApplicationValidity) {
        // Uses the fact that OplogApplicationValidity is ordered by increasing requirements
        ret = oplogApplicationValidity > ret ? oplogApplicationValidity : ret;
    };

    // Insert the top level applyOps command into the stack.
    toCheck.emplace(std::make_pair(0, cmdObj));

    while (!toCheck.empty()) {
        size_t depth;
        BSONObj applyOpsObj;
        std::tie(depth, applyOpsObj) = toCheck.top();
        toCheck.pop();

        checkBSONType(BSONType::array, applyOpsObj.firstElement());
        // Check if the applyOps command is empty. This is probably not something that should
        // happen, so require a superuser to do this.
        if (applyOpsObj.firstElement().Array().empty()) {
            demandAuthorization(OplogApplicationValidity::kNeedsSuperuser);
        }

        // createCollection and renameCollection are only allowed to be applied
        // individually. Ensure there is no create/renameCollection in a batch
        // of size greater than 1.
        if (applyOpsObj.firstElement().Array().size() > 1) {
            for (const BSONElement& e : applyOpsObj.firstElement().Array()) {
                checkBSONType(BSONType::object, e);
                auto oplogEntry = e.Obj();
                if (checkCOperationType(oplogEntry, "create"sv) ||
                    checkCOperationType(oplogEntry, "renameCollection"sv)) {
                    demandAuthorization(OplogApplicationValidity::kNeedsSuperuser);
                }
            }
        }

        // For each applyOps command, iterate the ops.
        for (BSONElement element : applyOpsObj.firstElement().Array()) {
            checkBSONType(BSONType::object, element);
            BSONObj opObj = element.Obj();

            // Applying an entry with using a given FCV requires superuser privileges,
            // as it may create inconsistencies if it doesn't match the current FCV.
            if (opObj.hasField(repl::OplogEntryBase::kVersionContextFieldName)) {
                uassert(
                    10296501, "versionContext is not allowed inside nested applyOps", depth == 0);
                demandAuthorization(OplogApplicationValidity::kNeedsSuperuser);
            }

            bool opHasUUIDs = operationContainsUUID(opObj);

            // If the op uses any UUIDs at all then the user must possess extra privileges.
            if (opHasUUIDs) {
                demandAuthorization(OplogApplicationValidity::kNeedsUseUUID);
            }
            if (opHasUUIDs && checkCOperationType(opObj, "create"sv)) {
                // If the op is 'c' and forces the server to ingest a collection
                // with a specific, user defined UUID.
                demandAuthorization(OplogApplicationValidity::kNeedsForceAndUseUUID);
            }

            if (checkCOperationType(opObj, "dropDatabase"sv)) {
                // dropDatabase is not allowed to run inside a nested applyOps command.
                // Typically applyOps takes the global write lock, but dropDatabase requires the
                // lock not to be taken. We allow it on a top-level applyOps as a special case,
                // but running it inside a nested applyOps is non-trivial and does not fulfill any
                // use case, so we disallow it and return an error instead.
                uassert(9585500, "dropDatabase is not allowed inside nested applyOps", depth == 0);
            }

            // If the op contains a nested applyOps...
            if (checkCOperationType(opObj, "applyOps"sv)) {
                // And we've recursed too far, then bail out.
                uassert(ErrorCodes::FailedToParse,
                        "Too many nested applyOps",
                        depth < maxApplyOpsDepth);

                // Otherwise, if the op contains an applyOps, but we haven't recursed too far:
                // extract the applyOps command, and insert it into the stack.
                checkBSONType(BSONType::object, opObj["o"]);
                BSONObj oObj = opObj["o"].Obj();
                toCheck.emplace(std::make_pair(depth + 1, std::move(oObj)));
            }
        }
    }

    return ret;
}

/*
 * Helper function that re-creates the given applyOpsObj with the 'rid' field removed from all
 * operations. This function calls itself recursively on nested applyOps commands.
 * It performs some validation of the input object but it is not intended to do an extensive
 * validation as that is done prior via validateApplyOpsCommand. The nesting level of applyOps is
 * not checked in this function as it is also validated in validateApplyOpsCommand.
 */
void _removeRidFieldFromOps(const BSONObj& applyOpsObj, BSONObjBuilder& builder) {
    checkBSONType(BSONType::array, applyOpsObj.firstElement());
    {
        BSONArrayBuilder arr(builder.subarrayStart("applyOps"));

        // For each applyOps command, iterate the ops.
        for (BSONElement element : applyOpsObj.firstElement().Array()) {
            BSONObj opObj = element.Obj();

            // If the op contains a nested applyOps, filter it recursively
            if (checkCOperationType(opObj, "applyOps"sv)) {
                BSONObjBuilder opBuilder(arr.subobjStart());
                // Copy all non-'o', non-'rid' elements
                for (auto&& elem : opObj) {
                    if (elem.fieldNameStringData() != "o"sv &&
                        elem.fieldNameStringData() != "rid"sv) {
                        opBuilder.append(elem);
                    }
                }

                // Process the 'o' entry recursively
                {
                    BSONObjBuilder oBuilder(opBuilder.subobjStart("o"));
                    BSONObj oObj = opObj["o"].Obj();
                    _removeRidFieldFromOps(oObj, oBuilder);
                }
            } else {
                // Strip 'rid' from all ops unconditionally
                BSONObjBuilder opBuilder(arr.subobjStart());
                for (auto&& elem : opObj) {
                    if (elem.fieldNameStringData() != "rid"sv) {
                        opBuilder.append(elem);
                    }
                }
            }
        }
    }

    // Append any extra top-level fields verbatim (e.g. preCondition).
    // These are unknown to this function but must be preserved so the command
    // remains structurally equivalent after filtering.
    for (auto&& elem : applyOpsObj) {
        if (elem.fieldNameStringData() != "applyOps"sv) {
            builder.append(elem);
        }
    }
}

/*
 * Strip the 'rid' field from all operations in an applyOps command and return the filtered object.
 *
 * External tools use the applyOps command for migration/dump/restore use cases where 'rid' fields
 * are not valid in the target environment, so they must be removed from all applyOps invocations.
 */
BSONObj removeRidFieldFromOps(const BSONObj& applyOpsObj) {
    BSONObjBuilder builder;
    _removeRidFieldFromOps(applyOpsObj, builder);
    return builder.obj();
}

class ApplyOpsCmd : public BasicCommand {
public:
    ApplyOpsCmd() : BasicCommand("applyOps") {}

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kNever;
    }

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return true;
    }

    std::string help() const override {
        return "internal command to apply oplog entries\n{ applyOps : [ ] }";
    }

    Status checkAuthForOperation(OperationContext* opCtx,
                                 const DatabaseName& dbName,
                                 const BSONObj& cmdObj) const override {
        OplogApplicationValidity validity = validateApplyOpsCommand(opCtx, cmdObj);
        return OplogApplicationChecks::checkAuthForOperation(opCtx, dbName, cmdObj, validity);
    }

    bool run(OperationContext* opCtx,
             const DatabaseName& dbName,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {

        ReplicaSetDDLTracker::ScopedReplicaSetDDL scopedReplicaSetDDL(
            opCtx, std::vector<NamespaceString>{});

        validateApplyOpsCommand(opCtx, cmdObj);

        boost::optional<DisableDocumentValidationForInternalOp> maybeDisableValidation;
        if (shouldBypassDocumentValidationForCommand(cmdObj))
            maybeDisableValidation.emplace(opCtx);

        auto status = OplogApplicationChecks::checkOperationArray(cmdObj.firstElement());
        uassertStatusOK(status);

        // TODO (SERVER-30217): When a write concern is provided to the applyOps command, we
        // normally wait on the OpTime of whichever operation successfully completed last. This is
        // erroneous, however, if the last operation in the array happens to be a write no-op and
        // thus isn’t assigned an OpTime. Let the second to last operation in the applyOps be write
        // A, the last operation in applyOps be write B. Let B do a no-op write and let the
        // operation that caused B to be a no-op be C. If C has an OpTime after A but before B,
        // then we won’t wait for C to be replicated and it could be rolled back, even though B
        // was acknowledged. To fix this, we should wait for replication of the node’s last applied
        // OpTime if the last write operation was a no-op write.

        // We set the OplogApplication::Mode argument based on the mode argument given in the
        // command object. If no mode is given, default to the 'kApplyOpsCmd' mode.
        repl::OplogApplication::Mode oplogApplicationMode =
            repl::OplogApplication::Mode::kApplyOpsCmd;  // the default mode.
        std::string oplogApplicationModeString;
        status = bsonExtractStringField(
            cmdObj, repl::ApplyOps::kOplogApplicationModeFieldName, &oplogApplicationModeString);

        if (status.isOK()) {
            auto modeSW = repl::OplogApplication::parseMode(oplogApplicationModeString);
            if (!modeSW.isOK()) {
                // Unable to parse the mode argument.
                uassertStatusOK(modeSW.getStatus().withContext(
                    str::stream() << "Could not parse " +
                        std::string{repl::ApplyOps::kOplogApplicationModeFieldName}));
            }
            oplogApplicationMode = modeSW.getValue();
        } else if (status != ErrorCodes::NoSuchKey) {
            // NoSuchKey means the user did not supply a mode.
            uassertStatusOK(status.withContext(str::stream()
                                               << "Could not parse out "
                                               << repl::ApplyOps::kOplogApplicationModeFieldName));
        }

        BSONObj cmdObjFiltered = removeRidFieldFromOps(cmdObj);
        validateApplyOpsStorageOptions(opCtx, cmdObjFiltered);
        const auto applyOpsStatus =
            repl::applyOps(opCtx, dbName, cmdObjFiltered, oplogApplicationMode, &result);

        if (isStaleShardingMetadataError(applyOpsStatus.code())) {
            // Set the error on the OperationShardingState so that the shard ServiceEntryPoint can
            // react to it.
            OperationShardingState::get(opCtx).setShardingOperationFailedStatus(applyOpsStatus);
        }

        return CommandHelpers::appendCommandStatusNoThrow(result, applyOpsStatus);
    }
};
MONGO_REGISTER_COMMAND(ApplyOpsCmd).forShard();

}  // namespace repl
}  // namespace mongo
