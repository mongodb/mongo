// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/util/builder.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/basic_types_gen.h"
#include "mongo/db/commands.h"
#include "mongo/db/commands/generic_servers_gen.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/database_name.h"
#include "mongo/db/log_process_details.h"
#include "mongo/db/metrics_filtering_util.h"
#include "mongo/db/metrics_policy_manager.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_util.h"
#include "mongo/logv2/ramlog.h"
#include "mongo/platform/compiler.h"
#include "mongo/scripting/engine.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/net/socket_utils.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand


namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

struct AdminOnlyNoTenant {
    static constexpr bool kAdminOnly = true;
    static constexpr bool kAllowedWithSecurityToken = false;
    static constexpr bool kRequiresAuthzChecks = true;
};

template <typename RequestT, typename Traits = AdminOnlyNoTenant>
class GenericTC : public TypedCommand<GenericTC<RequestT, Traits>> {
public:
    using Request = RequestT;
    using Reply = typename RequestT::Reply;
    using TC = TypedCommand<GenericTC<RequestT, Traits>>;

    class Invocation final : public TC::InvocationBase {
    public:
        using TC::InvocationBase::InvocationBase;
        using TC::InvocationBase::request;

        void doCheckAuthorization(OperationContext* opCtx) const final;
        Reply typedRun(OperationContext* opCtx);

        bool supportsWriteConcern() const final {
            return false;
        }

        NamespaceString ns() const final {
            return NamespaceString(request().getDbName());
        }
    };

    bool adminOnly() const final {
        return Traits::kAdminOnly;
    }

    bool allowedWithSecurityToken() const final {
        return Traits::kAllowedWithSecurityToken;
    }

    typename TC::AllowedOnSecondary secondaryAllowed(ServiceContext*) const final {
        return TC::AllowedOnSecondary::kAlways;
    }

    bool requiresAuthzChecks() const override {
        return Traits::kRequiresAuthzChecks;
    }
};

struct AnyDbAllowTenantRequiresNoAuthz {
    static constexpr bool kAdminOnly = false;
    static constexpr bool kAllowedWithSecurityToken = true;
    static constexpr bool kRequiresAuthzChecks = false;
};

// { features: 1 }
using FeaturesCmd = GenericTC<FeaturesCommand, AnyDbAllowTenantRequiresNoAuthz>;
template <>
void FeaturesCmd::Invocation::doCheckAuthorization(OperationContext* opCtx) const {
    if (request().getOidReset().value_or(false)) {
        auto* as = AuthorizationSession::get(opCtx->getClient());
        uassert(ErrorCodes::Unauthorized,
                "Not authorized to reset machine identifier",
                as->isAuthorizedForActionsOnResource(
                    ResourcePattern::forClusterResource(request().getDbName().tenantId()),
                    ActionType::oidReset));
    }
}

template <>
FeaturesReply FeaturesCmd::Invocation::typedRun(OperationContext*) {
    FeaturesReply reply;
    if (auto engine = getGlobalScriptEngine()) {
        reply.setJs(FeaturesReplyJS(engine->utf8Ok()));
    }

    if (request().getOidReset().value_or(false)) {
        reply.setOidMachineOld(static_cast<long>(OID::getMachineId()));
        OID::regenMachineId();
    }

    reply.setOidMachine(static_cast<long>(OID::getMachineId()));
    return reply;
}
MONGO_REGISTER_COMMAND(FeaturesCmd).forRouter().forShard();

struct AnyDbNoTenantRequiresAuthz {
    static constexpr bool kAdminOnly = false;
    static constexpr bool kAllowedWithSecurityToken = false;
    static constexpr bool kRequiresAuthzChecks = true;
};

// { hostInfo: 1 }
using HostInfoCmd = GenericTC<HostInfoCommand, AnyDbNoTenantRequiresAuthz>;
template <>
void HostInfoCmd::Invocation::doCheckAuthorization(OperationContext* opCtx) const {
    auto* as = AuthorizationSession::get(opCtx->getClient());
    uassert(ErrorCodes::Unauthorized,
            "Not authorized to read hostInfo",
            as->isAuthorizedForActionsOnResource(
                ResourcePattern::forClusterResource(request().getDbName().tenantId()),
                ActionType::hostInfo));
}
template <>
HostInfoReply HostInfoCmd::Invocation::typedRun(OperationContext* opCtx) {
    // Critical to observability and diagnosability, categorize as immediate priority.
    ScopedAdmissionPriority<ExecutionAdmissionContext> skipAdmissionControl(
        opCtx, AdmissionContext::Priority::kExempt);

    ProcessInfo p;

    HostInfoSystemReply system;
    system.setCurrentTime(Date_t::now());
    system.setHostname(prettyHostName(opCtx->getClient()->getLocalPort()));
    system.setCpuAddrSize(static_cast<int>(p.getAddrSize()));
    system.setMemSizeMB(static_cast<long>(p.getSystemMemSizeMB()));
    system.setMemLimitMB(static_cast<long>(p.getMemSizeMB()));
    system.setNumCores(static_cast<int>(p.getNumLogicalCores()));
    const auto num_cores_avl_to_process = p.getNumCoresAvailableToProcess();
    // Adding the num cores available to process only if API returns successfully ie. value >=0
    if (num_cores_avl_to_process >= 0) {
        system.setNumCoresAvailableToProcess(static_cast<int>(num_cores_avl_to_process));
    }

    system.setNumPhysicalCores(static_cast<int>(p.getNumPhysicalCores()));
    system.setNumCpuSockets(static_cast<int>(p.getNumCpuSockets()));
    system.setCpuArch(p.getArch());
    system.setNumaEnabled(p.hasNumaEnabled());
    system.setNumNumaNodes(static_cast<int>(p.getNumNumaNodes()));

    HostInfoOsReply os;
    os.setType(p.getOsType());
    os.setName(p.getOsName());
    os.setVersion(p.getOsVersion());

    HostInfoReply reply;
    reply.setSystem(std::move(system));
    reply.setOs(std::move(os));

    // OS-specific information.
    BSONObjBuilder extra;
    p.appendSystemDetails(extra);
    reply.setExtra(extra.obj());

    auto& metricsPolicyManager = MetricsPolicyManager::get(opCtx);
    bool requireFiltering = metricsPolicyManager.requiresFiltering(
        opCtx, MetricsCategoryEnum::kHostInfo, /*forceFiltered=*/false);

    if (requireFiltering) {
        const auto& matcher =
            metricsPolicyManager.getAllowlistMatcher(MetricsCategoryEnum::kHostInfo);
        BSONObjBuilder bob;
        metrics_filtering_util::appendPaths(bob, reply.toBSON(), matcher);
        reply = HostInfoReply::parseOwned(bob.obj());
    }

    return reply;
}
MONGO_REGISTER_COMMAND(HostInfoCmd).forRouter().forShard();

// { getCmdLineOpts: 1}
using GetCmdLineOptsCmd = GenericTC<GetCmdLineOptsCommand>;
template <>
void GetCmdLineOptsCmd::Invocation::doCheckAuthorization(OperationContext* opCtx) const {
    auto* as = AuthorizationSession::get(opCtx->getClient());
    uassert(ErrorCodes::Unauthorized,
            "Not authorized to read command line options",
            as->isAuthorizedForActionsOnResource(
                ResourcePattern::forClusterResource(request().getDbName().tenantId()),
                ActionType::getCmdLineOpts));
}
template <>
GetCmdLineOptsReply GetCmdLineOptsCmd::Invocation::typedRun(OperationContext* opCtx) {
    // Critical to observability and diagnosability, categorize as immediate priority.
    ScopedAdmissionPriority<ExecutionAdmissionContext> skipAdmissionControl(
        opCtx, AdmissionContext::Priority::kExempt);

    GetCmdLineOptsReply reply;
    reply.setArgv(serverGlobalParams.argvArray);
    reply.setParsed(serverGlobalParams.parsedOpts);

    auto& metricsPolicyManager = MetricsPolicyManager::get(opCtx);
    bool requireFiltering = metricsPolicyManager.requiresFiltering(
        opCtx, MetricsCategoryEnum::kGetCmdLineOpts, /*forceFiltered=*/false);

    if (requireFiltering) {
        const auto& matcher =
            metricsPolicyManager.getAllowlistMatcher(MetricsCategoryEnum::kGetCmdLineOpts);
        BSONObjBuilder bob;
        metrics_filtering_util::appendPaths(bob, reply.toBSON(), matcher);
        reply = GetCmdLineOptsReply::parseOwned(bob.obj());
    }

    return reply;
}
MONGO_REGISTER_COMMAND(GetCmdLineOptsCmd).forRouter().forShard();

// { logRotate: 1 || string }
using LogRotateCmd = GenericTC<LogRotateCommand>;
template <>
void LogRotateCmd::Invocation::doCheckAuthorization(OperationContext* opCtx) const {
    auto* as = AuthorizationSession::get(opCtx->getClient());
    uassert(ErrorCodes::Unauthorized,
            "Not authorized to rotate logs",
            as->isAuthorizedForActionsOnResource(
                ResourcePattern::forClusterResource(request().getDbName().tenantId()),
                ActionType::logRotate));
}
template <>
OkReply LogRotateCmd::Invocation::typedRun(OperationContext* opCtx) {
    auto arg = request().getCommandParameter();
    boost::optional<std::string_view> logType = boost::none;
    if (holds_alternative<std::string>(arg)) {
        logType = std::get<std::string>(arg);
    }

    logv2::LogRotateErrorAppender minorErrors;
    auto status = logv2::rotateLogs(serverGlobalParams.logRenameOnRotate,
                                    logType,
                                    [&minorErrors](Status err) { minorErrors.append(err); });

    // Mask the detailed error message so file paths & host info are not
    // revealed to the client, but keep the real status code as a hint.
    constexpr auto rotateErrmsg = "Log rotation failed due to one or more errors"sv;
    uassert(status.code(), rotateErrmsg, status.isOK());

    logProcessDetailsForLogRotate(opCtx->getServiceContext());

    status = minorErrors.getCombinedStatus();
    if (!status.isOK()) {
        LOGV2_ERROR(6221501, "Log rotation failed", "error"_attr = status);
        uasserted(status.code(), rotateErrmsg);
    }

    return OkReply();
}
MONGO_REGISTER_COMMAND(LogRotateCmd).forRouter().forShard();

// The reply message is rejected by OpMsgBuilder::finish() past kOpMsgReplyBSONBufferMaxSize, so
// budget the log data below that with room for the rest of the reply. getSnapshot() charges each
// line a per-line allowance to cover its BSON array element framing (type byte, index name,
// length field, terminator).
constexpr size_t kMaxGetLogReplyBytes = kOpMsgReplyBSONBufferMaxSize - (64 * 1024);
constexpr size_t kGetLogPerLineOverheadBytes = 32;
static_assert(kMaxGetLogReplyBytes + (16 * 1024) <= size_t{kOpMsgReplyBSONBufferMaxSize});

// { getLog: '*' or 'logName' }
// We use BasicCommand here instead of TypedCommand
// to avoid having to do an extra set of string copies
// or risk log lines falling out of scope.
MONGO_FAIL_POINT_DEFINE(hangInGetLog);
class GetLogCmd : public BasicCommand {
public:
    GetLogCmd() : BasicCommand("getLog") {}

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const final {
        return AllowedOnSecondary::kAlways;
    }
    bool supportsWriteConcern(const BSONObj& cmd) const final {
        return false;
    }

    bool adminOnly() const final {
        return true;
    }

    Status checkAuthForOperation(OperationContext* opCtx,
                                 const DatabaseName& dbName,
                                 const BSONObj&) const final {
        auto* as = AuthorizationSession::get(opCtx->getClient());
        if (!as->isAuthorizedForActionsOnResource(
                ResourcePattern::forClusterResource(dbName.tenantId()), ActionType::getLog)) {
            return {ErrorCodes::Unauthorized, "Not authorized to get log"};
        }
        return Status::OK();
    }

    std::string help() const final {
        return "{ getLog : '*' }  OR { getLog : 'global' }";
    }

    bool run(OperationContext* opCtx,
             const DatabaseName&,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) final {
        // Critical to observability and diagnosability, categorize as immediate priority.
        ScopedAdmissionPriority<ExecutionAdmissionContext> skipAdmissionControl(
            opCtx, AdmissionContext::Priority::kExempt);

        if (MONGO_unlikely(hangInGetLog.shouldFail())) {
            LOGV2(5113600, "Hanging in getLog");
            hangInGetLog.pauseWhileSet();
        }

        auto request = GetLogCommand::parse(cmdObj, IDLParserContext{"getLog"});
        auto logName = request.getCommandParameter();
        if (logName == "*") {
            auto names = logv2::RamLog::getNames();

            BSONArrayBuilder arr(result.subarrayStart("names"sv));
            for (const auto& name : names) {
                arr.append(name);
            }
            arr.doneFast();

        } else {
            logv2::RamLog* ramlog = logv2::RamLog::getIfExists(logName);
            uassert(ErrorCodes::OperationFailed,
                    str::stream() << "No log named '" << logName << "'",
                    ramlog != nullptr);

            // Appending to the reply can fail an assertion (e.g. BufBuilder's size massert), and
            // assertions log. That log record goes through RamLog::write, which would self-deadlock
            // on the RamLog mutex if this thread still held it, so take a snapshot first.
            const auto snapshot =
                ramlog->getSnapshot(kMaxGetLogReplyBytes, kGetLogPerLineOverheadBytes);

            result.appendNumber("totalLinesWritten",
                                static_cast<long long>(snapshot.totalLinesWritten));
            if (snapshot.truncated) {
                result.append("truncated", true);
            }

            BSONArrayBuilder arr(result.subarrayStart("log"));
            for (const auto& line : snapshot.lines) {
                arr.append(line);
            }
            arr.doneFast();
        }

        return true;
    }
};
MONGO_REGISTER_COMMAND(GetLogCmd).forRouter().forShard();

struct ClearLogCmdTraitsRequiresAuthz {
    static constexpr bool kAdminOnly = true;
    static constexpr bool kAllowedWithSecurityToken = false;
    static constexpr bool kRequiresAuthzChecks = false;
};

// { clearLog: 'name' }
using ClearLogCmd = GenericTC<ClearLogCommand, ClearLogCmdTraitsRequiresAuthz>;
template <>
void ClearLogCmd::Invocation::doCheckAuthorization(OperationContext* opCtx) const {
    // We don't perform authorization,
    // so refuse to authorize this when test commands are not enabled.
    invariant(getTestCommandsEnabled());
}

template <>
OkReply ClearLogCmd::Invocation::typedRun(OperationContext* opCtx) {
    auto logName = request().getCommandParameter();
    uassert(
        ErrorCodes::InvalidOptions, "Only the 'global' log can be cleared", logName == "global");

    auto log = logv2::RamLog::getIfExists(std::string{logName});
    invariant(log);
    log->clear();

    return OkReply();
}
MONGO_REGISTER_COMMAND(ClearLogCmd).testOnly().forRouter().forShard();

}  // namespace
}  // namespace mongo
