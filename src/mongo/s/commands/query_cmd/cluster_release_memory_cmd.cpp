// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/status.h"
#include "mongo/db/auth/authorization_checks.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/commands.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/release_memory_gen.h"
#include "mongo/db/query/client_cursor/release_memory_util.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/util/assert_util.h"

#include <set>
#include <string>
#include <vector>

#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {

namespace {

MONGO_FAIL_POINT_DEFINE(clusterReleaseMemoryHangAfterPinCursor);

class ClusterReleaseMemoryCmd final : public TypedCommand<ClusterReleaseMemoryCmd> {
public:
    using Request = ReleaseMemoryCommandRequest;

    const std::set<std::string>& apiVersions() const final {
        return kNoApiVersions;
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool adminOnly() const final {
        return false;
    }

    bool allowedInTransactions() const final {
        return true;
    }

    bool allowedWithSecurityToken() const final {
        return true;
    }

    bool enableDiagnosticPrintingOnFailure() const final {
        return true;
    }

    class Invocation final : public InvocationBase {
    public:
        using InvocationBase::InvocationBase;

        ReleaseMemoryCommandReply typedRun(OperationContext* opCtx) {
            ReleaseMemoryCommandRequest request = this->request();

            auto cursorManager = Grid::get(opCtx)->getCursorManager();
            auto cursorIds = request.getCommandParameter();

            std::vector<CursorId> cursorsReleased;
            std::vector<CursorId> cursorsNotFound;
            std::vector<CursorId> cursorsCurrentlyPinned;
            std::vector<ReleaseMemoryError> errors;

            auto handleError = [&](CursorId cursorId, Status status) {
                ReleaseMemoryError error{cursorId};
                error.setStatus(status);
                errors.push_back(std::move(error));
                LOGV2_ERROR(9745602,
                            "ReleaseMemory returned unexpected status",
                            "cursorId"_attr = cursorId,
                            "status"_attr = status.toString());
            };

            for (CursorId id : cursorIds) {
                auto const authzSession = AuthorizationSession::get(opCtx->getClient());
                ReleaseMemoryAuthzCheckFn authChecker =
                    [&authzSession](ReleaseMemoryAuthzCheckFnInputType ns) -> Status {
                    return auth::checkAuthForReleaseMemory(authzSession, ns);
                };

                auto pinnedCursor =
                    cursorManager->checkOutCursor(id,
                                                  opCtx,
                                                  authChecker,
                                                  ClusterCursorManager::AuthCheck::kCheckSession,
                                                  definition()->getName(),
                                                  /*pinsSinceRegistration=*/false);

                if (pinnedCursor.isOK()) {
                    ScopeGuard killCursorGuard([&pinnedCursor] {
                        // Something went wrong. Return the cursor as exhausted so that it's deleted
                        // immediately.
                        pinnedCursor.getValue().returnCursor(
                            ClusterCursorManager::CursorState::Exhausted);
                    });

                    Status response = Status::OK();
                    {
                        if (MONGO_unlikely(clusterReleaseMemoryHangAfterPinCursor.shouldFail())) {
                            LOGV2(10546602,
                                  "releaseMemoryHangAfterPinCursor fail point enabled. Blocking "
                                  "until failpoint is disabled");
                            clusterReleaseMemoryHangAfterPinCursor.pauseWhileSet(opCtx);
                        }

                        // If the 'failGetMoreAfterCursorCheckout' failpoint is enabled, throw an
                        // exception with the given 'errorCode' value, or ErrorCodes::InternalError
                        // if 'errorCode' is omitted.
                        auto nss = ns();
                        failReleaseMemoryAfterCursorCheckout.executeIf(
                            [&](const BSONObj& data) {
                                auto errorCode =
                                    (data["errorCode"]
                                         ? ErrorCodes::Error{data["errorCode"].safeNumberInt()}
                                         : ErrorCodes::InternalError);
                                response = Status{
                                    errorCode,
                                    "Hit the 'failReleaseMemoryAfterCursorCheckout' failpoint"};
                            },
                            [&opCtx, nss](const BSONObj& data) {
                                auto dataForFailCommand = data.addField(
                                    BSON("failCommands" << BSON_ARRAY("releaseMemory"))
                                        .firstElement());
                                auto* command = CommandHelpers::findCommand(opCtx, "releaseMemory");
                                return CommandHelpers::shouldActivateFailCommandFailPoint(
                                    dataForFailCommand, nss, command, opCtx->getClient());
                            });
                    }
                    if (response.isOK()) {
                        response = pinnedCursor.getValue()->releaseMemory();
                    }

                    Status interruptStatus = opCtx->checkForInterruptNoAssert();

                    // Check the status and decide where the result should go. If releaseMemory
                    // succeeded, but operation was interrupted, cursor will be killed anyway.
                    if (response.isOK() && interruptStatus.isOK()) {
                        // A concurrent failed change stream rebuild may mark the replacement cursor
                        // for removal on return, so this return destroys it; report it as no longer
                        // registered. The reverse ordering leaves only a stale status, not a leak.
                        const bool cursorRemoved = pinnedCursor.getValue().returnCursor(
                            ClusterCursorManager::CursorState::NotExhausted);
                        if (cursorRemoved) {
                            cursorsNotFound.push_back(id);
                        } else {
                            cursorsReleased.push_back(id);
                        }
                        killCursorGuard.dismiss();
                    } else {
                        handleError(id, response.isOK() ? interruptStatus : response);
                        if (!interruptStatus.isOK()) {
                            break;
                        }

                        // Do not destroy the cursor if the error is any of the errors in
                        // 'safeErrorCodes' since for those errors we can guarantee that the data
                        // has not been corrupted and it is safe to continue the execution.
                        // NOLINTNEXTLINE needs audit
                        static const std::unordered_set<ErrorCodes::Error> safeErrorCodes{
                            ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed,
                            ErrorCodes::CursorInUse,
                            ErrorCodes::CursorNotFound};

                        // These errors should never reach this level since they are verified when
                        // the response is received in the async results merger.
                        tassert(10657800,
                                str::stream() << "ErrorCode " << response.codeString()
                                              << " is safe and should not have been propagated",
                                safeErrorCodes.find(response.code()) == safeErrorCodes.end());

                        // This is the error propagated when any of the shards returns a non fatal
                        // error.
                        if (response.code() == ErrorCodes::ReleaseMemoryShardError) {
                            pinnedCursor.getValue().returnCursor(
                                ClusterCursorManager::CursorState::NotExhausted);
                            killCursorGuard.dismiss();
                        }
                    }
                } else if (pinnedCursor.getStatus().code() == ErrorCodes::CursorInUse) {
                    cursorsCurrentlyPinned.push_back(id);
                } else if (pinnedCursor.getStatus().code() == ErrorCodes::CursorNotFound) {
                    cursorsNotFound.push_back(id);
                } else {
                    handleError(id, pinnedCursor.getStatus());
                }
            }

            return ReleaseMemoryCommandReply{std::move(cursorsReleased),
                                             std::move(cursorsNotFound),
                                             std::move(cursorsCurrentlyPinned),
                                             std::move(errors)};
        }

    private:
        bool supportsWriteConcern() const override {
            return false;
        }

        NamespaceString ns() const override {
            return NamespaceString::makeCommandNamespace(db());
        }

        const DatabaseName& db() const override {
            return request().getDbName();
        }

        void doCheckAuthorization(OperationContext* opCtx) const final {

            auto cursorIds = this->request().getCommandParameter();

            // Check each cursor to verify that it has privileges to release memory on it.
            for (CursorId id : cursorIds) {
                auto const authzSession = AuthorizationSession::get(opCtx->getClient());
                ReleaseMemoryAuthzCheckFn authChecker =
                    [&authzSession](ReleaseMemoryAuthzCheckFnInputType ns) -> Status {
                    return auth::checkAuthForReleaseMemory(authzSession, ns);
                };

                auto status =
                    Grid::get(opCtx)->getCursorManager()->checkAuthCursor(opCtx, id, authChecker);

                // audit::logReleaseMemoryAuthzCheck(opCtx->getClient(), nss, id, status.code());
                if (!status.isOK()) {
                    if (status.code() == ErrorCodes::CursorNotFound) {
                        // Not found isn't an authorization issue.
                        // run() will raise it as a return value.
                        continue;
                    }
                    uassertStatusOK(status);  // throws
                }
            }
        }
    };
};

MONGO_REGISTER_COMMAND(ClusterReleaseMemoryCmd).forRouter();


}  // namespace
}  // namespace mongo
