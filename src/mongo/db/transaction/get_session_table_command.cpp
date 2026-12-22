// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/commands.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/transaction/get_session_table_gen.h"
#include "mongo/db/transaction/session_table_manager.h"
#include "mongo/util/assert_util.h"

#include <utility>
#include <vector>

namespace mongo {
namespace {

class GetSessionTableCommand final : public TypedCommand<GetSessionTableCommand> {
public:
    using Request = GetSessionTable;
    using Reply = Request::Reply;

    bool adminOnly() const final {
        return true;
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const final {
        return AllowedOnSecondary::kAlways;
    }

    class Invocation final : public InvocationBase {
    public:
        using InvocationBase::InvocationBase;

        Reply typedRun(OperationContext* opCtx) {
            Reply reply;
            reply.setEnabled(SessionTableManager::isEnabled());
            std::vector<BSONObj> records;
            if (reply.getEnabled()) {
                const auto& table = SessionTableManager::get(opCtx->getServiceContext())->table();
                for (const auto& record : table.getAllRecords()) {
                    opCtx->checkForInterrupt();
                    records.push_back(record->toBSON());
                }
            }
            reply.setEntries(std::move(records));
            return reply;
        }

    private:
        NamespaceString ns() const final {
            return {};
        }

        bool supportsWriteConcern() const final {
            return false;
        }

        ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel level,
                                                     bool isImplicitDefault) const final {
            static const Status unsupported{ErrorCodes::InvalidOptions,
                                            "getSessionTable supports only local read concern"};
            static const Status defaultNotPermitted{
                ErrorCodes::InvalidOptions, "getSessionTable does not permit default read concern"};
            return {{level != repl::ReadConcernLevel::kLocalReadConcern, unsupported},
                    defaultNotPermitted};
        }

        void doCheckAuthorization(OperationContext* opCtx) const final {
            uassert(ErrorCodes::Unauthorized,
                    "getSessionTable requires the internal action on the cluster resource",
                    AuthorizationSession::get(opCtx->getClient())
                        ->isAuthorizedForActionsOnResource(
                            ResourcePattern::forClusterResource(request().getDbName().tenantId()),
                            ActionType::internal));
        }
    };
};

MONGO_REGISTER_COMMAND(GetSessionTableCommand).testOnly().forShard();

}  // namespace
}  // namespace mongo
