// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/host/extension_command.h"

#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/extension/host/command_execution_context.h"
#include "mongo/db/extension/host/extension_host_utils.h"
#include "mongo/db/extension/host/resolved_collection_target.h"
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/idl/command_generic_argument.h"
#include "mongo/logv2/log.h"

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kExtension

namespace mongo::extension::host {

namespace {

ClusterRole toClusterRole(MongoExtensionCommandClusterRoleEnum role) {
    switch (role) {
        case MongoExtensionCommandClusterRoleEnum::kShard:
            return ClusterRole::ShardServer;
        case MongoExtensionCommandClusterRoleEnum::kRouter:
            return ClusterRole::RouterServer;
        case MongoExtensionCommandClusterRoleEnum::kBoth:
            return {ClusterRole::ShardServer, ClusterRole::RouterServer};
    }
    MONGO_UNREACHABLE_TASSERT(13730003);
}

/**
 * Top-level reply fields that the host owns. Errors must be returned through the status, and the
 * remaining fields are appended by the host after the command runs.
 */
constexpr std::array kReservedReplyFields{
    "ok", "errmsg", "code", "codeName", "$clusterTime", "operationTime", "writeConcernError"};

// TODO SPM-4543: Remove this function when removing the legacy search index management commands.
bool isSearchIndexManagementCommand(std::string_view cmdName) {
    return cmdName == "createSearchIndexes" || cmdName == "updateSearchIndex" ||
        cmdName == "dropSearchIndex";
}

/**
 * Removes generic arguments (fields handled by the command processing layer, e.g. 'lsid' or
 * 'writeConcern') from the request before it crosses the API boundary. An extension would otherwise
 * have to keep its own copy of the server-defined generic-argument list for parsing.
 */
BSONObj stripGenericArguments(const BSONObj& cmdObj) {
    BSONObjBuilder bob;
    BSONObjIterator it(cmdObj);

    // The first element names the command, which is never a generic argument.
    bob.append(it.next());

    while (it.more()) {
        const auto elem = it.next();
        if (!isGenericArgument(elem.fieldNameStringData())) {
            bob.append(elem);
        }
    }
    return bob.obj();
}

}  // namespace

ExtensionCommand::ExtensionCommand(CommandDescriptorHandle descriptor,
                                   MongoExtensionCommandStaticProperties properties)
    : BasicCommand(descriptor->getName()),
      _descriptor(std::move(descriptor)),
      _properties(std::move(properties)) {}

void ExtensionCommand::registerCommand(CommandDescriptorHandle descriptor) {
    const std::string cmdName{descriptor->getName()};

    if (!feature_flags::gFeatureFlagExtensionCommands.isEnabled()) {
        LOGV2(13730005,
              "Extension commands are disabled; skipping command registration",
              "commandName"_attr = cmdName);
        return;
    }

    if (isSearchIndexManagementCommand(cmdName) &&
        !feature_flags::gFeatureFlagExtensionSearchIndexManagement.isEnabled()) {
        LOGV2(13730008,
              "The legacy search index management commands are in use; skipping registration of "
              "the extension-provided counterpart",
              "commandName"_attr = cmdName);
        return;
    }

    uassert(ErrorCodes::ExtensionError,
            fmt::format("Invalid extension command name '{}'", cmdName),
            !cmdName.empty() && cmdName.front() != '$' &&
                cmdName.find_first_of(std::string_view{".\0", 2}) == std::string::npos);

    auto properties = MongoExtensionCommandStaticProperties::parse(
        descriptor->getProperties(), IDLParserContext(fmt::format("{} properties", cmdName)));
    const auto declaredRoles = toClusterRole(properties.getClusterRole());

    // Registries exist only for the roles this process serves, and are built before extensions
    // load. Check each of them for a name collision before registering into any:
    // CommandRegistry::registerCommand() fatally asserts on a duplicate name, and an extension must
    // not shadow a built-in or another extension's command.
    std::vector<ClusterRole> roles;
    for (auto role : {ClusterRole::ShardServer, ClusterRole::RouterServer}) {
        if (declaredRoles.has(role) && getGlobalServiceContext()->getService(role)) {
            uassert(ErrorCodes::ExtensionError,
                    fmt::format("Extension command '{}' is already registered for the {} role",
                                cmdName,
                                toString(role)),
                    !getCommandRegistry(role)->findCommand(cmdName));
            roles.push_back(role);
        }
    }

    for (auto role : roles) {
        LOGV2(13730006,
              "Registering extension command",
              "commandName"_attr = cmdName,
              "role"_attr = toString(role));
        auto command = std::make_unique<ExtensionCommand>(descriptor, properties);
        command->initializeClusterRole(role);
        getCommandRegistry(role)->registerCommand(command.release());
    }
}

Command::AllowedOnSecondary ExtensionCommand::secondaryAllowed(ServiceContext*) const {
    switch (_properties.getAllowedOnSecondary()) {
        case MongoExtensionCommandAllowedOnSecondaryEnum::kAlways:
            return AllowedOnSecondary::kAlways;
        case MongoExtensionCommandAllowedOnSecondaryEnum::kNever:
            return AllowedOnSecondary::kNever;
        case MongoExtensionCommandAllowedOnSecondaryEnum::kOptIn:
            return AllowedOnSecondary::kOptIn;
    }
    MONGO_UNREACHABLE_TASSERT(13730007);
}

Command::ReadWriteType ExtensionCommand::getReadWriteType() const {
    switch (_properties.getReadWriteType()) {
        case MongoExtensionCommandReadWriteTypeEnum::kRead:
            return ReadWriteType::kRead;
        case MongoExtensionCommandReadWriteTypeEnum::kWrite:
            return ReadWriteType::kWrite;
        case MongoExtensionCommandReadWriteTypeEnum::kCommand:
            return ReadWriteType::kCommand;
    }
    MONGO_UNREACHABLE_TASSERT(13730004);
}

Status ExtensionCommand::checkAuthForOperation(OperationContext* opCtx,
                                               const DatabaseName& dbName,
                                               const BSONObj& cmdObj) const {
    const auto& requiredPrivileges = _properties.getRequiredPrivileges();
    if (requiredPrivileges.empty()) {
        // A command that does not require privileges can be run by any authenticated user.
        return Status::OK();
    }

    auto* authSession = AuthorizationSession::get(opCtx->getClient());
    for (const auto& privilege : requiredPrivileges) {
        // Each declared privilege is checked against the resource named by its own resource
        // pattern.
        const auto resource =
            privilege.getResourcePattern() == MongoExtensionPrivilegeResourcePatternEnum::kDatabase
            ? ResourcePattern::forDatabaseName(dbName)
            : parseResourcePattern(dbName, cmdObj);

        if (!authSession->isAuthorizedForActionsOnResource(
                resource, static_properties_util::toActionSet(privilege))) {
            return {ErrorCodes::Unauthorized,
                    fmt::format("not authorized to run command '{}'", getName())};
        }
    }
    return Status::OK();
}

bool ExtensionCommand::run(OperationContext* opCtx,
                           const DatabaseName& dbName,
                           const BSONObj& cmdObj,
                           BSONObjBuilder& result) {
    const auto nss = parseNs(dbName, cmdObj);
    // A command that names no collection has nothing to resolve. A time-series target is an error
    // for a command, unlike for an aggregation stage.
    host_connector::ResolvedCollectionTarget target{.nss = nss};
    target = resolveCollectionTarget(opCtx,
                                     nss,
                                     /*failOnTsColl=*/true,
                                     fmt::format(" of extension command '{}'", getName()));
    host_connector::ResolvedCollectionTargetAdapter targetAdapter(target);

    host_connector::CommandExecutionContextAdapter execCtx(
        std::make_unique<CommandExecutionContext>(opCtx), _descriptor->getCapabilityVersion());
    const auto userCmd = stripGenericArguments(cmdObj);
    _descriptor->run(userCmd, targetAdapter.getAsBoundaryType(), execCtx, result);

    const auto reply = result.asTempObj();
    for (auto field : kReservedReplyFields) {
        uassert(ErrorCodes::ExtensionError,
                fmt::format("Extension command '{}' returned the reserved reply field '{}'",
                            getName(),
                            field),
                !reply.hasField(field));
    }
    return true;
}

}  // namespace mongo::extension::host
