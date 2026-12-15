// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/commands.h"

#include "mongo/base/error_extra_info.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/util/bson_extract.h"
#include "mongo/db/audit.h"
#include "mongo/db/auth/auth_options_gen.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/validated_tenancy_scope.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/curop.h"
#include "mongo/db/curop_diagnostic_printer.h"
#include "mongo/db/error_labels.h"
#include "mongo/db/exec/mutable_bson/algorithm.h"
#include "mongo/db/exec/mutable_bson/document.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/service_context.h"
#include "mongo/db/stats/server_read_concern_metrics.h"
#include "mongo/db/stats/server_write_concern_metrics.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/version_context.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/idl/command_generic_argument.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/traces/sampler/sampler.h"
#include "mongo/platform/compiler.h"
#include "mongo/rpc/metadata/client_metadata.h"
#include "mongo/rpc/op_msg_rpc_impls.h"
#include "mongo/rpc/rewrite_state_change_errors.h"
#include "mongo/rpc/write_concern_error_detail.h"
#include "mongo/transport/session.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/static_immortal.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/node_hash_map.h>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {
using namespace std::literals::string_view_literals;

const std::set<std::string> kNoApiVersions = {};
const std::set<std::string> kApiVersions1 = {"1"};

namespace {

const int kFailedFindCommandDebugLevel = 3;

const char kWriteConcernField[] = "writeConcern";

// Returns true if found to be authorized, false if undecided. Throws if unauthorized.
bool checkAuthorizationImplPreParse(OperationContext* opCtx,
                                    const Command* command,
                                    const OpMsgRequest& request) {
    const auto& validatedTenancyScope = request.validatedTenancyScope;
    auto client = opCtx->getClient();
    if (client->isInDirectClient())
        return true;

    auto authzSession = AuthorizationSession::get(client);
    uassert(ErrorCodes::ReauthenticationRequired,
            fmt::format("Command {} requires reauthentication since the current authorization "
                        "session has expired. Please re-auth.",
                        command->getName()),
            !command->requiresAuth() || !authzSession->isExpired());

    if (!AuthorizationManager::get(opCtx->getService())->isAuthEnabled()) {
        // Running without auth, so everything should be allowed except remotely invoked
        // commands that have the 'localHostOnlyIfNoAuth' restriction.
        uassert(ErrorCodes::Unauthorized,
                str::stream() << command->getName()
                              << " must run from localhost when running db without auth",
                !command->adminOnly() || !command->localHostOnlyIfNoAuth() ||
                    client->getIsLocalHostConnection());
        return true;  // Blanket authorization: don't need to check anything else.
    }

    if (authzSession->isUsingLocalhostBypass())
        return false;  // Still can't decide on auth because of the localhost bypass.

    uassert(ErrorCodes::Unauthorized,
            str::stream() << "Command " << command->getName() << " requires authentication",
            !command->requiresAuth() || authzSession->isAuthenticated() ||
                (validatedTenancyScope && validatedTenancyScope->hasAuthenticatedUser()));

    // Reached by both authenticated and unauthenticated clients: the uassert above only
    // rejects auth-required commands from unauthenticated clients, so a no-auth command sent
    // by an authenticated client still reaches here.
    // An unauthenticated client must not be
    // allowed to supply a readConcern/writeConcern field.
    //
    // The
    // rejectConcernsFromUnauthenticatedClients server parameter provides a temporary escape
    // hatch for pre-auth workflows that rely on sending a concern.
    const bool isAuthenticated = authzSession->isAuthenticated() ||
        (validatedTenancyScope && validatedTenancyScope->hasAuthenticatedUser());
    if (!isAuthenticated && rejectConcernsFromUnauthenticatedClients.load()) {
        // Reject on field presence (pre-parse) so
        // we never parse untrusted concern contents (hasField is true for any value including
        // null/empty objects, which is the intended conservative behavior).
        if (request.body.hasField(repl::ReadConcernArgs::kReadConcernFieldName)) {
            ServerReadConcernMetrics::get(opCtx)->recordRejectedUnauth();
            uasserted(ErrorCodes::Unauthorized,
                      "readConcern is not allowed from an unauthenticated client");
        }
        if (request.body.hasField(WriteConcernOptions::kWriteConcernField)) {
            ServerWriteConcernMetrics::get(opCtx)->recordRejectedUnauth();
            uasserted(ErrorCodes::Unauthorized,
                      "writeConcern is not allowed from an unauthenticated client");
        }
    }

    return false;
}

void checkAuthForRawData(OperationContext* opCtx,
                         const GenericArguments& genArg,
                         const OpMsgRequest& request) {
    if (!genArg.getRawData())
        return;
    auto ns = NamespaceStringUtil::deserialize(request.parseDbName(),
                                               request.body.firstElement().valueStringDataSafe());
    auto authSession = AuthorizationSession::get(opCtx->getClient());
    uassert(
        ErrorCodes::Unauthorized,
        "Not authorized to run command with rawData",
        authSession->isAuthorizedForActionsOnNamespace(ns, ActionType::performRawDataOperations) ||
            authSession->isAuthorizedForActionsOnNamespace(ns, ActionType::internal));
}

auto getCommandInvocationHooks =
    ServiceContext::declareDecoration<std::unique_ptr<CommandInvocationHooks>>();

class CommandNameAtomRegistry {
public:
    size_t lookup(std::string_view s);

private:
    StringMap<size_t> _atoms;
    std::mutex _mutex;
};

size_t CommandNameAtomRegistry::lookup(std::string_view s) {
    std::lock_guard lock(_mutex);

    auto itr = _atoms.find(s);
    if (itr != _atoms.end()) {
        return itr->second;
    }

    size_t nextIdx = _atoms.size();
    _atoms[s] = nextIdx;
    return nextIdx;
}

BSONObj appendWCToObj(const BSONObj& cmdObj, WriteConcernOptions newWC) {
    // Append all original fields except the writeConcern field to the new command.
    BSONObjBuilder cmdObjWithWriteConcern;
    for (const auto& elem : cmdObj) {
        const auto name = elem.fieldNameStringData();
        if (name != "writeConcern" && !cmdObjWithWriteConcern.hasField(name)) {
            cmdObjWithWriteConcern.append(elem);
        }
    }

    // Finally, add the new write concern.
    cmdObjWithWriteConcern.append(kWriteConcernField, newWC.toBSON());
    return cmdObjWithWriteConcern.obj();
}

}  // namespace

bool prepareForFLERewrite(OperationContext* opCtx,
                          const boost::optional<EncryptionInformation>& encryptionInformation) {
    // Check if request has encryption information set.
    // Only if encryption information is set, we can do the actual FLE rewriting.
    if (!encryptionInformation) {
        return false;
    }
    // Make OperationContext forget about diagnostics, so it won't leak sensitive field
    // information into them.
    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        CurOp::get(opCtx)->setShouldOmitDiagnosticInformation(lk, true);
    }
    const auto processed = encryptionInformation->getCrudProcessed().value_or(false);
    uassert(12783100,
            "External users cannot have encryptionInformation.crudProcessed enabled",
            !processed ||
                AuthorizationSession::get(opCtx->getClient())
                    ->isAuthorizedForActionsOnResource(
                        ResourcePattern::forClusterResource(boost::none), ActionType::internal));
    // Prevent duplicate rewriting.
    return !processed;
}

void CommandInvocationHooks::set(ServiceContext* serviceContext,
                                 std::unique_ptr<CommandInvocationHooks> hooks) {
    getCommandInvocationHooks(serviceContext) = std::move(hooks);
}

//////////////////////////////////////////////////////////////
// CommandHelpers

BSONObj CommandHelpers::runCommandDirectly(OperationContext* opCtx, const OpMsgRequest& request) {
    auto command = getCommandRegistry(opCtx)->findCommand(request.getCommandName());
    invariant(command);
    rpc::OpMsgReplyBuilder replyBuilder;
    std::unique_ptr<CommandInvocation> invocation;
    try {
        invocation = command->parse(opCtx, request);
        invocation->run(opCtx, &replyBuilder);
        auto body = replyBuilder.getBodyBuilder();
        CommandHelpers::extractOrAppendOk(body);
    } catch (const ExceptionFor<ErrorCodes::StaleConfig>&) {
        // These exceptions are intended to be handled at a higher level.
        throw;
    } catch (const DBException& ex) {
        if (ex.code() == ErrorCodes::Unauthorized) {
            CommandHelpers::auditLogAuthEvent(opCtx, invocation.get(), request, ex.code());
        }
        auto body = replyBuilder.getBodyBuilder();
        body.resetToEmpty();
        appendCommandStatusNoThrow(body, ex.toStatus());
    }
    return replyBuilder.releaseBody();
}

void CommandHelpers::runCommandInvocation(OperationContext* opCtx,
                                          CommandInvocation* invocation,
                                          rpc::ReplyBuilderInterface* response) {
    auto&& hooks = getCommandInvocationHooks(opCtx->getServiceContext());
    if (hooks) {
        hooks->onBeforeRun(opCtx, invocation);
    }

    // Capture diagnostics for failures such as tasserts, invariants, and segfaults that may occur
    // during execution of eligible commands. No work is done on the hot-path; all computation of
    // these diagnostics is done lazily during failure handling. This line just creates an RAII
    // object which holds references to objects on this stack frame, which will be used to print
    // diagnostics in the event of a failure.
    ScopedDebugInfo cmdDiagnostics("curOpDiagnostics", diagnostic_printers::CurOpPrinter{opCtx});

    invocation->run(opCtx, response);

    if (hooks) {
        hooks->onAfterRun(opCtx, invocation, response);
    }
}

void CommandHelpers::auditLogAuthEvent(OperationContext* opCtx,
                                       const CommandInvocation* invocation,
                                       const OpMsgRequest& request,
                                       ErrorCodes::Error err) {
    class Hook final : public audit::CommandInterface {
    public:
        Hook(const CommandInvocation* invocation, const OpMsgRequest& request)
            : _invocation(invocation) {
            if (_invocation) {
                _nss = _invocation->ns();
                _name = _invocation->definition()->getName();
            } else {
                _nss = NamespaceString(request.parseDbName());
                _name = std::string{request.getCommandName()};
            }
        }

        void snipForLogging(mutablebson::Document* cmdObj) const override {
            if (_invocation) {
                _invocation->definition()->snipForLogging(cmdObj);
            }
        }

        std::set<std::string_view> sensitiveFieldNames() const override {
            if (_invocation) {
                return _invocation->definition()->sensitiveFieldNames();
            }
            return {};
        }

        std::string_view getName() const override {
            return _name;
        }

        NamespaceString ns() const override {
            return _nss;
        }

        bool redactArgs() const override {
            return !_invocation;
        }

    private:
        const CommandInvocation* _invocation;
        NamespaceString _nss;
        std::string _name;
    };

    // Always audit errors other than Unauthorized.
    //
    // When we get Unauthorized (usually),
    // then only audit if our Command definition wants it (default),
    // or if we don't know our Command definition.
    if ((err != ErrorCodes::Unauthorized) || !invocation ||
        invocation->definition()->auditAuthorizationFailure()) {
        audit::logCommandAuthzCheck(opCtx->getClient(), request, Hook(invocation, request), err);
    }
}

void CommandHelpers::uassertNoDocumentSequences(std::string_view commandName,
                                                const OpMsgRequest& request) {
    uassert(40472,
            str::stream() << "The " << commandName
                          << " command does not support document sequences.",
            request.sequences.empty());
}

std::string CommandHelpers::parseNsFullyQualified(const BSONObj& cmdObj) {
    const auto ns = IDLParserContext::checkAndAssertCollectionName(cmdObj.firstElement(), false);
    uassert(ErrorCodes::InvalidNamespace,
            str::stream() << "Invalid namespace specified '" << ns << "'",
            NamespaceString::isValid(ns));
    return std::string{ns};
}

NamespaceString CommandHelpers::parseNsCollectionRequired(const DatabaseName& dbName,
                                                          const BSONObj& cmdObj) {
    const auto coll = IDLParserContext::checkAndAssertCollectionName(cmdObj.firstElement(), false);
    NamespaceString nss(NamespaceStringUtil::deserialize(dbName, coll));
    uassert(ErrorCodes::InvalidNamespace,
            str::stream() << "Invalid namespace specified '" << nss.toStringForErrorMsg() << "'",
            nss.isValid());
    return nss;
}

NamespaceStringOrUUID CommandHelpers::parseNsOrUUID(const DatabaseName& dbName,
                                                    const BSONObj& cmdObj) {
    BSONElement first = cmdObj.firstElement();
    if (first.type() == BSONType::binData && first.binDataType() == BinDataType::newUUID) {
        return {dbName, uassertStatusOK(UUID::parse(first))};
    } else {
        const NamespaceString nss(parseNsCollectionRequired(dbName, cmdObj));
        ensureValidCollectionName(nss);
        return nss;
    }
}

void CommandHelpers::ensureValidCollectionName(const NamespaceString& nss) {
    uassert(ErrorCodes::InvalidNamespace,
            str::stream() << "Invalid collection name specified '" << nss.toStringForErrorMsg()
                          << "'",
            (NamespaceString::validCollectionName(nss.coll()) ||
             nss == NamespaceString::kLocalOplogDollarMain));
}

NamespaceString CommandHelpers::parseNsFromCommand(const DatabaseName& dbName,
                                                   const BSONObj& cmdObj) {
    BSONElement first = cmdObj.firstElement();
    if (first.type() != BSONType::string && first.type() != BSONType::symbol)
        return NamespaceString(dbName);
    return NamespaceStringUtil::deserialize(dbName, cmdObj.firstElement().valueStringData());
}

ResourcePattern CommandHelpers::resourcePatternForNamespace(const NamespaceString& ns) {
    if (!NamespaceString::validCollectionComponent(ns)) {
        return ResourcePattern::forDatabaseName(ns.dbName());
    }
    return ResourcePattern::forExactNamespace(ns);
}

bool CommandHelpers::appendCommandStatusNoThrow(BSONObjBuilder& result, const Status& status) {
    appendSimpleCommandStatus(result, status.isOK(), status.reason());
    BSONObj tmp = result.asTempObj();
    if (!status.isOK() && !tmp.hasField("code")) {
        result.append("code", status.code());
        result.append("codeName", ErrorCodes::errorString(status.code()));
    }
    if (auto extraInfo = status.extraInfo()) {
        extraInfo->serialize(&result);
    }
    // If the command has errored, assert that it satisfies the IDL-defined requirements on a
    // command error reply.
    // Only validate error reply in test mode so that we don't expose users to errors if we
    // construct an invalid error reply.
    if (!status.isOK() && getTestCommandsEnabled()) {
        try {
            ErrorReply::parse(result.asTempObj(), IDLParserContext("appendCommandStatusNoThrow"));
        } catch (const DBException&) {
            invariant(false,
                      "invalid error-response to a command constructed in "
                      "CommandHelpers::appendComandStatusNoThrow. All erroring command responses "
                      "must comply with the format specified by the IDL-defined struct ErrorReply, "
                      "defined in idl/basic_types.idl");
        }
    }
    return status.isOK();
}

void CommandHelpers::appendSimpleCommandStatus(BSONObjBuilder& result,
                                               bool ok,
                                               const std::string& errmsg) {
    BSONObj tmp = result.asTempObj();
    bool have_ok = tmp.hasField("ok");
    bool need_errmsg = !ok && !tmp.hasField("errmsg");

    if (!have_ok)
        result.append("ok", ok ? 1.0 : 0.0);

    if (need_errmsg) {
        result.append("errmsg", errmsg);
    }
}

bool CommandHelpers::extractOrAppendOk(BSONObjBuilder& reply) {
    if (auto okField = reply.asTempObj()["ok"]) {
        // If ok is present, use its truthiness.
        return okField.trueValue();
    }

    // Missing "ok" field is an implied success.
    reply.append("ok", 1.0);
    return true;
}

Status CommandHelpers::extractOrAppendOkAndGetStatus(BSONObjBuilder& reply) {
    auto replyObj = reply.asTempObj();
    auto okField = replyObj["ok"];
    if (!okField) {
        reply.append("ok", 1.0);
        return Status::OK();
    }

    if (okField.trueValue()) {
        return Status::OK();
    }

    return getErrorStatusFromCommandResult(replyObj);
}

void CommandHelpers::appendCommandWCStatus(BSONObjBuilder& result,
                                           const Status& awaitReplicationStatus,
                                           const WriteConcernResult& wcResult) {
    if (!awaitReplicationStatus.isOK() && !result.hasField("writeConcernError")) {
        WriteConcernErrorDetail wcError;
        wcError.setStatus(awaitReplicationStatus);
        BSONObjBuilder errInfoBuilder;
        if (wcResult.wTimedOut) {
            errInfoBuilder.append("wtimeout", true);
        }
        errInfoBuilder.append(kWriteConcernField, wcResult.wcUsed.toBSON());
        wcError.setErrInfo(errInfoBuilder.obj());
        result.append("writeConcernError", wcError.toBSON());
    }
}

void CommandHelpers::appendGenericReplyFields(const BSONObj& replyObjWithGenericReplyFields,
                                              const BSONObj& reply,
                                              BSONObjBuilder* replyBuilder) {
    replyBuilder->appendElements(reply);
    for (const auto& elem : filterCommandReplyForPassthrough(replyObjWithGenericReplyFields)) {
        const auto name = elem.fieldNameStringData();
        if (isGenericArgument(name) && !reply.hasField(name)) {
            replyBuilder->append(elem);
        }
    }
}

BSONObj CommandHelpers::appendGenericReplyFields(const BSONObj& replyObjWithGenericReplyFields,
                                                 const BSONObj& reply) {
    BSONObjBuilder b;
    appendGenericReplyFields(replyObjWithGenericReplyFields, reply, &b);
    return b.obj();
}

BSONObj CommandHelpers::appendMajorityWriteConcern(const BSONObj& cmdObj,
                                                   WriteConcernOptions defaultWC) {
    if (cmdObj.hasField(kWriteConcernField)) {
        auto parsedWC = uassertStatusOK(WriteConcernOptions::extractWCFromCommand(cmdObj));

        // The command has a writeConcern field and it's majority, so we can return it as-is.
        if (parsedWC.isMajority()) {
            return cmdObj;
        }

        parsedWC.w = WriteConcernOptions::kMajority;
        return appendWCToObj(cmdObj, parsedWC);
    }

    auto global = defaultMajorityWriteConcernDoNotUse();
    if (defaultWC.usedDefaultConstructedWC)
        return appendWCToObj(cmdObj, global);

    defaultWC.w = WriteConcernOptions::kMajority;
    defaultWC.wTimeout = std::max(defaultWC.wTimeout, global.wTimeout);
    return appendWCToObj(cmdObj, defaultWC);
}

BSONObj CommandHelpers::filterCommandRequestForPassthrough(const BSONObj& cmdObj) {
    BSONObjIterator cmdIter(cmdObj);
    BSONObjBuilder bob;
    filterCommandRequestForPassthrough(&cmdIter, &bob);
    return bob.obj();
}

void CommandHelpers::filterCommandRequestForPassthrough(BSONObjIterator* cmdIter,
                                                        BSONObjBuilder* requestBuilder) {
    while (cmdIter->more()) {
        auto elem = cmdIter->next();
        const auto name = elem.fieldNameStringData();
        if (name == "$readPreference") {
            BSONObjBuilder(requestBuilder->subobjStart("$queryOptions")).append(elem);
            continue;
        }
        if (!shouldForwardToShards(name))
            continue;
        requestBuilder->append(elem);
    }
}

void CommandHelpers::filterCommandReplyForPassthrough(const BSONObj& cmdObj,
                                                      BSONObjBuilder* output) {
    for (auto elem : cmdObj) {
        const auto name = elem.fieldNameStringData();
        if (!shouldForwardFromShards(name))
            continue;
        output->append(elem);
    }
}

BSONObj CommandHelpers::filterCommandReplyForPassthrough(const BSONObj& cmdObj) {
    BSONObjBuilder bob;
    filterCommandReplyForPassthrough(cmdObj, &bob);
    return bob.obj();
}

bool CommandHelpers::isHelpRequest(const BSONElement& helpElem) {
    return !helpElem.eoo() && helpElem.trueValue();
}

bool CommandHelpers::uassertShouldAttemptParse(OperationContext* opCtx,
                                               const Command* command,
                                               const OpMsgRequest& request) {
    try {
        return checkAuthorizationImplPreParse(opCtx, command, request);
    } catch (const ExceptionFor<ErrorCodes::Unauthorized>& e) {
        if (command->auditAuthorizationFailure()) {
            CommandHelpers::auditLogAuthEvent(opCtx, nullptr, request, e.code());
        }
        throw;
    }
}

void CommandHelpers::uassertCommandRunWithMajority(std::string_view commandName,
                                                   const WriteConcernOptions& writeConcern) {
    uassert(ErrorCodes::InvalidOptions,
            fmt::format("\"{}\" must be called with majority writeConcern, got: {} ",
                        commandName,
                        writeConcern.toBSON().toString()),
            writeConcern.isMajority());
}

namespace {
const CommandNameAtom countAtom("count"sv);
}  // namespace

void CommandHelpers::canUseTransactions(const std::vector<NamespaceString>& namespaces,
                                        Command* command,
                                        bool allowTransactionsOnConfigDatabase) {
    uassert(ErrorCodes::OperationNotSupportedInTransaction,
            "Cannot run 'count' in a multi-document transaction. Please see "
            "http://dochub.mongodb.org/core/transaction-count for a recommended alternative.",
            command->getNameAtom() != countAtom);

    uassert(ErrorCodes::OperationNotSupportedInTransaction,
            str::stream() << "Cannot run '" << command->getName()
                          << "' in a multi-document transaction.",
            command->allowedInTransactions());

    for (auto& nss : namespaces) {
        const auto dbName = nss.dbName();

        uassert(ErrorCodes::OperationNotSupportedInTransaction,
                str::stream() << "Cannot run command against the '" << dbName.toStringForErrorMsg()
                              << "' database in a transaction.",
                !dbName.isLocalDB());

        uassert(ErrorCodes::OperationNotSupportedInTransaction,
                str::stream() << "Cannot run command against the '" << nss.toStringForErrorMsg()
                              << "' collection in a transaction.",
                !(nss.isSystemDotProfile() || nss.isSystemDotViews()));

        if (allowTransactionsOnConfigDatabase) {
            uassert(ErrorCodes::OperationNotSupportedInTransaction,
                    "Cannot run command against the config.transactions namespace in a transaction"
                    "on a sharded cluster.",
                    nss != NamespaceString::kSessionTransactionsTableNamespace);
        } else {
            uassert(ErrorCodes::OperationNotSupportedInTransaction,
                    "Cannot run command against the config database in a transaction.",
                    !dbName.isConfigDB());
        }
    }
}

constexpr std::string_view CommandHelpers::kHelpFieldName;

MONGO_FAIL_POINT_DEFINE(failCommand);
MONGO_FAIL_POINT_DEFINE(waitInCommandMarkKillOnClientDisconnect);

// A decoration representing error labels specified in a failCommand failpoint that has affected a
// command in this OperationContext.
const auto errorLabelsOverrideDecoration =
    OperationContext::declareDecoration<boost::optional<BSONArray>>();

boost::optional<BSONArray>& errorLabelsOverride(OperationContext* opCtx) {
    return (*opCtx)[errorLabelsOverrideDecoration];
}

bool CommandHelpers::shouldActivateFailCommandFailPoint(const BSONObj& data,
                                                        const CommandInvocation* invocation,
                                                        Client* client) {
    const Command* cmd = invocation->definition();
    NamespaceString nss;
    try {
        nss = invocation->ns();
    } catch (const ExceptionFor<ErrorCodes::InvalidNamespace>&) {
        return false;
    }
    return shouldActivateFailCommandFailPoint(data, nss, cmd, client);
}

bool CommandHelpers::shouldActivateFailCommandFailPoint(const BSONObj& data,
                                                        const NamespaceString& nss,
                                                        const Command* cmd,
                                                        Client* client) {
    if (cmd->getName() == "configureFailPoint"sv)  // Banned even if in failCommands.
        return false;

    if (!(data.hasField("failLocalClients") && data.getBoolField("failLocalClients")) &&
        !client->session()) {
        return false;
    }

    auto threadName = client->desc();
    auto appName = std::string_view();
    if (auto clientMetadata = ClientMetadata::get(client)) {
        appName = clientMetadata->getApplicationName();
    }

    auto isInternalThreadOrClient = !client->session() || client->isInternalClient();
    bool isOnPriorityPort = client->session() && client->session()->isConnectedToPriorityPort();

    if (data.hasField("threadName") && (threadName != data.getStringField("threadName"))) {
        return false;  // only activate failpoint on thread from certain client
    }

    if (data.hasField("appName") && (appName != data.getStringField("appName"))) {
        return false;  // only activate failpoint on connection with a certain appName
    }

    if (!isOnPriorityPort) {
        auto el = data.getField("priorityPortOnly");
        if (el.isBoolean() && el.boolean())
            return false;
    }

    if (data.hasField("namespace")) {
        const auto fpNss = NamespaceStringUtil::parseFailPointData(data, "namespace"sv);
        if (nss != fpNss) {
            return false;
        }
    }

    if (!(data.hasField("failInternalCommands") && data.getBoolField("failInternalCommands")) &&
        isInternalThreadOrClient) {
        return false;
    }

    if (client->isInDirectClient()) {
        bool failDirectClientCommands = data.hasField("failDirectClientCommands")
            ? data.getBoolField("failDirectClientCommands")
            : true;
        if (!failDirectClientCommands) {
            return false;
        }
    }

    if (data.hasField("failAllCommands") && data.getBoolField("failAllCommands")) {
        // "failCommandsExcept" is an allowlist that only applies when "failAllCommands" is set:
        // commands matching any entry are exempt from the failpoint. Aliases registered on the
        // same command class are honored (e.g. listing "isMaster" also exempts "ismaster"), but
        // "hello" and "isMaster" are separate command classes and must each be listed to exempt
        // both.
        if (auto exemptField = data["failCommandsExcept"]; exemptField.type() == BSONType::array) {
            for (auto&& exemptCmd : exemptField.Array()) {
                if (exemptCmd.type() == BSONType::string &&
                    cmd->hasAlias(exemptCmd.valueStringData())) {
                    LOGV2_DEBUG(12322200,
                                1,
                                "Skipping 'failCommand' failpoint for command exempt via "
                                "'failCommandsExcept'",
                                "data"_attr = data,
                                "threadName"_attr = threadName,
                                "appName"_attr = appName,
                                logAttrs(nss),
                                "isInternalClient"_attr = isInternalThreadOrClient,
                                "isOnPriorityPort"_attr = isOnPriorityPort,
                                "command"_attr = cmd->getName());
                    return false;
                }
            }
        }
        LOGV2_DEBUG(6348500,
                    1,
                    "Activating 'failCommand' failpoint for all commands",
                    "data"_attr = data,
                    "threadName"_attr = threadName,
                    "appName"_attr = appName,
                    logAttrs(nss),
                    "isInternalClient"_attr = isInternalThreadOrClient,
                    "isOnPriorityPort"_attr = isOnPriorityPort,
                    "command"_attr = cmd->getName());
        return true;
    }

    for (auto&& failCommand : data.getObjectField("failCommands")) {
        if (failCommand.type() == BSONType::string &&
            cmd->hasAlias(failCommand.valueStringData())) {
            LOGV2(4898500,
                  "Activating 'failCommand' failpoint",
                  "data"_attr = data,
                  "threadName"_attr = threadName,
                  "appName"_attr = appName,
                  logAttrs(nss),
                  "isInternalClient"_attr = isInternalThreadOrClient,
                  "command"_attr = cmd->getName());

            return true;
        }
    }

    return false;
}

void CommandHelpers::evaluateFailCommandFailPoint(OperationContext* opCtx,
                                                  const CommandInvocation* invocation) {
    bool closeConnection;
    bool blockConnection;
    bool hasErrorCode;
    /**
     * Default value is used to suppress the uassert for `errorExtraInfo` if `errorCode` is not set.
     */
    long long errorCode = ErrorCodes::OK;
    const Command* cmd = invocation->definition();
    failCommand.executeIf(
        [&](const BSONObj& data) {
            rpc::RewriteStateChangeErrors::onActiveFailCommand(opCtx, data);

            if (data.hasField(kErrorLabelsFieldName) &&
                data[kErrorLabelsFieldName].type() == BSONType::array) {
                // Propagate error labels specified in the failCommand failpoint to the
                // OperationContext decoration to override getErrorLabels() behaviors.
                invariant(!errorLabelsOverride(opCtx));
                errorLabelsOverride(opCtx).emplace(
                    data.getObjectField(kErrorLabelsFieldName).getOwned());
            }

            if (blockConnection) {
                if (data.hasField("blockTimeMS")) {
                    long long blockTimeMS = 0;
                    uassert(ErrorCodes::InvalidOptions,
                            "Failed to parse 'blockTimeMS'",
                            bsonExtractIntegerField(data, "blockTimeMS", &blockTimeMS).isOK());
                    uassert(ErrorCodes::InvalidOptions,
                            "'blockTimeMS' must be non-negative",
                            blockTimeMS >= 0);

                    LOGV2(20432,
                          "Blocking command via 'failCommand' failpoint",
                          "command"_attr = cmd->getName(),
                          "blockTime"_attr = Milliseconds{blockTimeMS});
                    opCtx->sleepFor(Milliseconds{blockTimeMS});
                } else {
                    LOGV2(10303900,
                          "Blocking command via 'failCommand' failpoint until failpoint is unset",
                          "command"_attr = cmd->getName());
                    failCommand.pauseWhileSet(opCtx);
                }
                LOGV2(20433,
                      "Unblocking command via 'failCommand' failpoint",
                      "command"_attr = cmd->getName());
            }

            auto tassert = [&] {
                bool b;
                Status st = bsonExtractBooleanField(data, "tassert", &b);
                if (st == ErrorCodes::NoSuchKey) {
                    return false;
                }
                uassertStatusOK(st);
                return b;
            }();

            auto raise = [&](const Status& status) {
                if (tassert) {
                    tassert(status);
                } else {
                    uassertStatusOK(status);
                }
            };

            std::string failpointMsg;
            uassertStatusOK(bsonExtractStringFieldWithDefault(
                data, "errorMsg", "Failing command via 'failCommand' failpoint", &failpointMsg));

            if (closeConnection) {
                opCtx->getClient()->session()->end();
                LOGV2(20431,
                      "Failing {command} via 'failCommand' failpoint: closing connection",
                      "command"_attr = cmd->getName());
                raise(Status(tassert ? ErrorCodes::Error(5704000) : ErrorCodes::Error(50985),
                             failpointMsg));
            }

            auto errorExtraInfo = [&]() -> boost::optional<BSONObj> {
                BSONElement e;
                Status st = bsonExtractTypedField(data, "errorExtraInfo", BSONType::object, &e);
                if (st == ErrorCodes::NoSuchKey)
                    return {};  // It's optional. Missing is allowed. Other errors aren't.
                uassertStatusOK(st);
                return {e.Obj()};
            }();

            if (errorExtraInfo) {
                LOGV2(20434,
                      "Failing {command} via 'failCommand' failpoint: returning {errorCode} and "
                      "{errorExtraInfo}",
                      "command"_attr = cmd->getName(),
                      "errorCode"_attr = errorCode,
                      "errorExtraInfo"_attr = errorExtraInfo);
                raise(Status(ErrorCodes::Error(errorCode), failpointMsg, *errorExtraInfo));

            } else if (hasErrorCode) {
                LOGV2(
                    20435,
                    "Failing command {command} via 'failCommand' failpoint: returning {errorCode}",
                    "command"_attr = cmd->getName(),
                    "errorCode"_attr = errorCode);
                raise(Status(ErrorCodes::Error(errorCode), failpointMsg));
            }
        },
        [&](const BSONObj& data) {
            closeConnection = data.hasField("closeConnection") &&
                bsonExtractBooleanField(data, "closeConnection", &closeConnection).isOK() &&
                closeConnection;
            hasErrorCode = data.hasField("errorCode") &&
                bsonExtractIntegerField(data, "errorCode", &errorCode).isOK();
            blockConnection = data.hasField("blockConnection") &&
                bsonExtractBooleanField(data, "blockConnection", &blockConnection).isOK() &&
                blockConnection;
            return shouldActivateFailCommandFailPoint(data, invocation, opCtx->getClient()) &&
                (closeConnection || blockConnection || hasErrorCode);
        });
}

void CommandHelpers::handleMarkKillOnClientDisconnect(OperationContext* opCtx,
                                                      bool shouldMarkKill) {
    if (opCtx->getClient()->isInDirectClient()) {
        return;
    }

    if (shouldMarkKill) {
        opCtx->markKillOnClientDisconnect();
    }

    waitInCommandMarkKillOnClientDisconnect.executeIf(
        [&](const BSONObj&) { waitInCommandMarkKillOnClientDisconnect.pauseWhileSet(opCtx); },
        [&](const BSONObj& obj) {
            auto md = ClientMetadata::get(opCtx->getClient());
            return md && (md->getApplicationName() == obj["appName"].str());
        });
}

void CommandHelpers::checkForInternalError(rpc::ReplyBuilderInterface* replyBuilder,
                                           bool isInternalClient) {
    if (isInternalClient) {
        return;
    }

    auto obj = replyBuilder->getBodyBuilder().asTempObj();
    if (auto e = obj.getField("code"); MONGO_unlikely(!e.eoo())) {
        const auto errorCode = static_cast<ErrorCodes::Error>(e.safeNumberInt());
        try {
            tassert(
                errorCode,
                fmt::format("Attempted to return an internal-only error to the client, errmsg: {}",
                            obj.getStringField("errmsg")),
                !ErrorCodes::isInternalOnly(errorCode));
        } catch (...) {
            // No need to throw as we only require the diagnostics provided by `tassert` and
            // do not want to close the connection.
        }
    }
}

namespace {
// We store the CommandInvocation as a shared_ptr on the OperationContext in case we need to persist
// the invocation past the lifetime of the op. If so, this shared_ptr can be copied off to another
// thread. If not, there is only one shared_ptr and the invocation goes out of scope when the op
// ends.
auto invocationForOpCtx = OperationContext::declareDecoration<std::shared_ptr<CommandInvocation>>();
}  // namespace

//////////////////////////////////////////////////////////////
// CommandInvocation

void CommandInvocation::set(OperationContext* opCtx,
                            std::shared_ptr<CommandInvocation> invocation) {
    invocationForOpCtx(opCtx) = std::move(invocation);
}

std::shared_ptr<CommandInvocation>& CommandInvocation::get(OperationContext* opCtx) {
    return invocationForOpCtx(opCtx);
}

CommandInvocation::~CommandInvocation() = default;

void CommandInvocation::checkAuthorization(OperationContext* opCtx,
                                           const OpMsgRequest& request) const {
    // Always send an authorization event to audit log, even if OK.
    // Not using a scope guard because auditLogAuthEvent could conceivably throw.
    try {
        const Command* c = definition();

        uassert(ErrorCodes::Unauthorized,
                str::stream() << c->getName() << " may only be run against the admin database.",
                !c->adminOnly() || db().isAdminDB());

        if (checkAuthorizationImplPreParse(opCtx, c, request)) {
            // Blanket authorization: don't need to check anything else.
        } else {
            try {
                checkAuthForRawData(opCtx, getGenericArguments(), request);
                doCheckAuthorization(opCtx);
            } catch (const ExceptionFor<ErrorCodes::Unauthorized>&) {
                namespace mmb = mutablebson;
                mmb::Document cmdToLog(request.body, mmb::Document::kInPlaceDisabled);
                c->snipForLogging(&cmdToLog);
                uasserted(ErrorCodes::Unauthorized,
                          str::stream() << "not authorized on " << db().toStringForErrorMsg()
                                        << " to execute command " << redact(cmdToLog.getObject()));
            }
        }
    } catch (const DBException& e) {
        LOGV2_OPTIONS(20436,
                      {logv2::LogComponent::kAccessControl},
                      "Checking authorization failed",
                      "error"_attr = e.toStatus());
        CommandHelpers::auditLogAuthEvent(opCtx, this, request, e.code());
        throw;
    }
    CommandHelpers::auditLogAuthEvent(opCtx, this, request, ErrorCodes::OK);
}

//////////////////////////////////////////////////////////////
// Command

class BasicCommandWithReplyBuilderInterface::Invocation final : public CommandInvocation {
public:
    Invocation(OperationContext*,
               const OpMsgRequest& request,
               BasicCommandWithReplyBuilderInterface* command)
        : CommandInvocation(command),
          _command(command),
          _request(request),
          _dbName(request.parseDbName()),
          _genericArgs(
              GenericArguments::parse(_request.body,
                                      IDLParserContext(_command->getName(),
                                                       request.validatedTenancyScope,
                                                       request.getValidatedTenantId(),
                                                       request.getSerializationContext()))) {}

private:
    void run(OperationContext* opCtx, rpc::ReplyBuilderInterface* result) override {
        bool ok = _command->runWithReplyBuilder(opCtx, _dbName, _request.body, result);
        if (!ok) {
            BSONObjBuilder bob = result->getBodyBuilder();
            CommandHelpers::appendSimpleCommandStatus(bob, ok);
        }
    }

    void explain(OperationContext* opCtx,
                 ExplainOptions::Verbosity verbosity,
                 rpc::ReplyBuilderInterface* result) override {
        uassertStatusOK(_command->explain(opCtx, _request, verbosity, result));
    }

    NamespaceString ns() const override {
        return _command->parseNs(_dbName, cmdObj());
    }

    const DatabaseName& db() const override {
        return _dbName;
    }

    bool supportsWriteConcern() const override {
        return _command->supportsWriteConcern(cmdObj());
    }

    ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel level,
                                                 bool isImplicitDefault) const override {
        return _command->supportsReadConcern(cmdObj(), level, isImplicitDefault);
    }

    bool supportsRawData() const override {
        return _command->supportsRawData();
    }

    bool isSubjectToIngressAdmissionControl() const override {
        return _command->isSubjectToIngressAdmissionControl();
    }

    bool supportsReadMirroring() const override {
        return _command->supportsReadMirroring(cmdObj());
    }

    DatabaseName getDBForReadMirroring() const override {
        invariant(cmdObj().isOwned());
        return _dbName;
    }

    void appendMirrorableRequest(BSONObjBuilder* bob) const override {
        invariant(cmdObj().isOwned());
        _command->appendMirrorableRequest(bob, cmdObj());
    }

    bool allowsAfterClusterTime() const override {
        return _command->allowsAfterClusterTime(cmdObj());
    }

    bool canIgnorePrepareConflicts() const override {
        return _command->canIgnorePrepareConflicts();
    }

    void doCheckAuthorization(OperationContext* opCtx) const override {
        uassertStatusOK(_command->checkAuthForOperation(opCtx, _dbName, _request.body));
    }

    const BSONObj& cmdObj() const {
        return _request.body;
    }

    const GenericArguments& getGenericArguments() const override {
        return _genericArgs;
    }

    BasicCommandWithReplyBuilderInterface* const _command;
    const OpMsgRequest _request;
    const DatabaseName _dbName;
    const GenericArguments _genericArgs;
};

CommandNameAtom::CommandNameAtom(std::string_view s) {
    static StaticImmortal<CommandNameAtomRegistry> registry;
    _atom = registry->lookup(s);
}

Command::~Command() = default;

void Command::snipForLogging(mutablebson::Document* cmdObj) const {
    auto sensitiveFields = sensitiveFieldNames();
    if (!sensitiveFields.empty()) {
        for (auto& sensitiveField : sensitiveFields) {
            for (mutablebson::Element element =
                     mutablebson::findFirstChildNamed(cmdObj->root(), sensitiveField);
                 element.ok();
                 element = mutablebson::findElementNamed(element.rightSibling(), sensitiveField)) {
                uassertStatusOK(element.setValueString("xxx"));
            }
        }
    }
}

bool Command::containsSensitiveFields(const OpMsgRequest& request) const {
    for (auto&& fieldName : sensitiveFieldNames()) {
        if (request.body.hasField(fieldName) || request.getSequence(fieldName)) {
            return true;
        }
    }
    return false;
}

BSONObj snipCommandForLogging(const Command* command, const BSONObj& cmdObj) {
    mutablebson::Document cmdToLog(cmdObj, mutablebson::Document::kInPlaceDisabled);
    command->snipForLogging(&cmdToLog);
    return cmdToLog.getObject();
}


std::unique_ptr<CommandInvocation> BasicCommandWithReplyBuilderInterface::parse(
    OperationContext* opCtx, const OpMsgRequest& request) {
    CommandHelpers::uassertNoDocumentSequences(getName(), request);
    return std::make_unique<Invocation>(opCtx, request, this);
}

Command::Command(std::string_view name, std::vector<std::string_view> aliases)
    : _name(std::string{name}), _aliases(std::move(aliases)) {}

void Command::initializeClusterRole(ClusterRole role) {
    // Commands served by mongos are entry points for sharded operations, so they are "upgraded" to
    // be sampled by default. Commands served by mongod inherit the sampling decision from the
    // mongos that dispatched them, if applicable.
    if (role.hasExclusively(ClusterRole::RouterServer)) {
        otel::traces::TracingSampler::get().sampleByDefault(_traceSpanName);
    }

    if (includeInCommandStats()) {
        for (auto&& [ptr, stat] : {
                 std::pair{&_commandsExecuted, "total"},
                 std::pair{&_commandsFailed, "failed"},
                 std::pair{&_commandsRejected, "rejected"},
             })
            *ptr = &*MetricBuilder<Counter64>{fmt::format("commands.{}.{}", _name, stat)}.setRole(
                role);
    }
    doInitializeClusterRole(role);
}

const std::set<std::string>& Command::apiVersions() const {
    return kNoApiVersions;
}

const std::set<std::string>& Command::deprecatedApiVersions() const {
    return kNoApiVersions;
}

bool Command::hasAlias(std::string_view alias) const {
    return getName() == alias ||
        std::find(_aliases.begin(), _aliases.end(), alias) != _aliases.end();
}

Status BasicCommandWithReplyBuilderInterface::explain(OperationContext* opCtx,
                                                      const OpMsgRequest& request,
                                                      ExplainOptions::Verbosity verbosity,
                                                      rpc::ReplyBuilderInterface* result) const {
    return {ErrorCodes::IllegalOperation, str::stream() << "Cannot explain cmd: " << getName()};
}

void Command::generateHelpResponse(OperationContext* opCtx,
                                   rpc::ReplyBuilderInterface* replyBuilder,
                                   const Command& command) {
    BSONObjBuilder helpBuilder;
    helpBuilder.append("help",
                       str::stream() << "help for: " << command.getName() << " " << command.help());
    replyBuilder->setCommandReply(helpBuilder.obj());
}

bool ErrmsgCommandDeprecated::run(OperationContext* opCtx,
                                  const DatabaseName& dbName,
                                  const BSONObj& cmdObj,
                                  BSONObjBuilder& result) {
    std::string errmsg;
    auto ok = errmsgRun(opCtx, dbName, cmdObj, errmsg, result);
    if (!errmsg.empty()) {
        CommandHelpers::appendSimpleCommandStatus(result, ok, errmsg);
    }
    return ok;
}

//////////////////////////////////////////////////////////////
// CommandRegistry

CommandRegistry* getCommandRegistry(ClusterRole role) {
    // Helper to build the registry for a given role. Called at most once per role, on the first
    // getCommandRegistry() call for that role -- normally the prewarmCommandRegistryMetrics Service
    // constructor action below, which runs during Service creation; otherwise the first command
    // dispatch. The result is stored in a static singleton and reused thereafter.
    static auto makeReg = [](ClusterRole role) {
        CommandRegistry reg;
        // Create a per-role unknown-command counter.
        auto unknowns = &*MetricBuilder<Counter64>{"commands.<UNKNOWN>"}.setRole(role);
        reg.setOnUnknownCommandCallback([unknowns] { unknowns->increment(); });
        globalCommandConstructionPlan().execute(&reg, role);
        return reg;
    };
    if (role.hasExclusively(ClusterRole::ShardServer)) {
        static StaticImmortal obj = makeReg(role);
        return &*obj;
    }
    if (role.hasExclusively(ClusterRole::RouterServer)) {
        static StaticImmortal obj = makeReg(role);
        return &*obj;
    }
    MONGO_UNREACHABLE;  // ClusterRole must be exclusively Shard or Router.
}

CommandRegistry* getCommandRegistry(Service* service) {
    return getCommandRegistry(service->role());
}

namespace {
// Pre-warm the per-role command registry as soon as a Service is created. Building the registry
// registers the `commands.<UNKNOWN>` counter and the per-command server-status metrics, which must
// happen on the main thread and (in mongod/mongos) before the MetricTreeSet is frozen.
//
// Services are created during ServiceContext construction (ServiceSet), which runs on the main
// thread at startup -- in mongod/mongos before the loadExtensions()/freeze() call during server
// startup (_initAndListen in mongod, runMongosServer in mongos), and in unit-test fixtures during
// setUp before any worker thread dispatches a command. Hooking here
// guarantees the metrics are registered on the main thread, pre-freeze, in *every* binary that has
// a command-dispatching Service: mongod, mongos, mongocryptd/mongotmock, and the unit-test
// binaries. This replaces the per-binary RegisterCommandMetrics initializers, which only covered
// mongod/mongos (missing mongod's router role and every other server-derived binary).
//
// Warming only the created Service's own role keeps this role-accurate: a binary never constructs
// commands for a role it does not serve.
const Service::ConstructorActionRegisterer prewarmCommandRegistryMetrics{
    "PrewarmCommandRegistryMetrics", [](Service* service) {
        // ServiceSet only ever creates ShardServer/RouterServer Services; guard defensively so an
        // unexpected role cannot trip the MONGO_UNREACHABLE in getCommandRegistry(ClusterRole).
        const auto role = service->role();
        if (role.hasExclusively(ClusterRole::ShardServer) ||
            role.hasExclusively(ClusterRole::RouterServer)) {
            getCommandRegistry(role);
        }
    }};
}  // namespace

void CommandRegistry::registerCommand(Command* command) {
    std::string_view name = command->getName();
    std::vector<std::string_view> aliases = command->getAliases();
    auto ep = std::make_unique<Entry>();
    ep->command = command;
    auto [cIt, cOk] = _commands.emplace(command, std::move(ep));
    invariant(cOk, fmt::format("Command identity collision: {}", name));

    // When a `Command*` is introduced to `_commands`, its names are introduced
    // to `_commandNames`.
    aliases.push_back(name);
    for (std::string_view key : aliases) {
        if (key.empty())
            continue;
        auto [nIt, nOk] = _commandNames.try_emplace(key, command);
        invariant(nOk, fmt::format("Command name collision: {}", key));
    }
}

Command* CommandRegistry::findCommand(std::string_view name) const {
    auto it = _commandNames.find(name);
    if (it == _commandNames.end()) {
        LOGV2_DEBUG(
            8097101, kFailedFindCommandDebugLevel, "Failed findCommand", "name"_attr = name);
        return nullptr;
    }
    return it->second;
}

CommandConstructionPlan& globalCommandConstructionPlan() {
    static StaticImmortal<CommandConstructionPlan> obj{};
    return *obj;
}

BSONObj toBSON(const CommandConstructionPlan::Entry& e) {
    BSONObjBuilder bob;
    bob.append("expr", e.expr);
    bob.append("roles", toString(e.roles.value_or(ClusterRole::None)));
    if (e.location)
        bob.append("loc", fmt::format("{}:{}", e.location->file_name(), e.location->line()));
    return bob.obj();
}

void CommandConstructionPlan::execute(CommandRegistry* registry,
                                      ClusterRole role,
                                      const std::function<bool(const Entry&)>& pred) const {
    LOGV2_DEBUG(8043400, 3, "Constructing Command objects from specs");
    StringMap<boost::optional<SourceLocation>> dupCheck;
    for (auto&& entry : entries()) {
        if (entry->testOnly && !getTestCommandsEnabled()) {
            LOGV2_DEBUG(8043401, 3, "Skipping test-only command", "entry"_attr = *entry);
            continue;
        }
        // Do not register feature-gated commands that cannot become enabled at runtime.
        if (entry->featureFlag && !entry->featureFlag->canBeEnabled()) {
            LOGV2_DEBUG(8043402, 3, "Skipping FeatureFlag gated command", "entry"_attr = *entry);
            continue;
        }
        if (!pred(*entry)) {
            LOGV2_DEBUG(8043403, 3, "Skipping command for failed predicate", "entry"_attr = *entry);
            continue;
        }
        // An unset predicate means the command never opted in to being replaced.
        if (entry->isReplacedByExtension && entry->isReplacedByExtension()) {
            LOGV2_DEBUG(13691500,
                        3,
                        "Skipping command in favor of its extension-defined counterpart",
                        "entry"_attr = *entry);
            continue;
        }
        auto c = entry->construct();
        {
            const std::string& name = c->getName();
            auto&& loc = entry->location;
            if (auto dup = dupCheck.find(name); dup != dupCheck.end()) {
                LOGV2_FATAL(10205200,
                            "Duplicate command",
                            "name"_attr = name,
                            "role"_attr = role,
                            "location"_attr = loc,
                            "dupLocation"_attr = dup->second);
            }
            dupCheck.insert({c->getName(), loc});
        }
        c->initializeClusterRole(role);
        LOGV2_DEBUG(8043404, 3, "Created", "command"_attr = c->getName(), "entry"_attr = *entry);
        registry->registerCommand(&*c);

        // In the future, we should get to the point where the registry owns the
        // command object. But we aren't there yet and they have to be leaked,
        // So we at least do it as an explicit choice here.
        static StaticImmortal leakedCommands = std::vector<std::unique_ptr<Command>>{};
        leakedCommands->push_back(std::move(c));
    }
}

void CommandConstructionPlan::execute(CommandRegistry* registry, ClusterRole role) const {
    execute(registry, role, [role](const auto& e) {
        invariant(e.roles, "All commands must have a role.");
        return e.roles->has(role);
    });
}

void CommandConstructionPlan::execute(CommandRegistry* registry,
                                      Service* service,
                                      const std::function<bool(const Entry&)>& pred) const {
    execute(registry, service ? service->role() : ClusterRole{}, pred);
}

void CommandConstructionPlan::execute(CommandRegistry* registry, Service* service) const {
    execute(registry, service->role());
}

}  // namespace mongo
