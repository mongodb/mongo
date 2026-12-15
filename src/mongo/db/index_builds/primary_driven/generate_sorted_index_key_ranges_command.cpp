// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/commands.h"
#include "mongo/db/index_builds/primary_driven/generate_sorted_index_key_ranges_gen.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/read_concern_args.h"

#include <string>
#include <utility>

namespace mongo::index_builds::primary_driven {
namespace {

/**
 * {
 *     _generateSortedIndexKeyRanges: <collection UUID>,
 *     $db: <database>,
 *     indexes: [<index name>, ...],
 *     start: <record id>,
 *     end: <record id>,
 *     readConcern: {level: "majority"},
 * }
 *
 * Stub: accepts the request and returns an exhausted cursor with no keys.
 */
class GenerateSortedIndexKeyRangesCommand final
    : public TypedCommand<GenerateSortedIndexKeyRangesCommand> {
public:
    using Request = GenerateSortedIndexKeyRanges;
    using Response = GenerateSortedIndexKeyRangesReply;

    std::string help() const override {
        return "Internal command for primary-driven index builds which generates sorted index "
               "keys for a range of a collection.";
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool maintenanceOk() const override {
        return false;
    }

    class Invocation final : public InvocationBase {
    public:
        using InvocationBase::InvocationBase;

        Response typedRun(OperationContext*) {
            GenerateSortedIndexKeyRangesCursor cursor;
            cursor.setCursorId(0);
            cursor.setNs(ns());
            cursor.setFirstBatch({});

            Response reply;
            reply.setCursor(std::move(cursor));
            return reply;
        }

    private:
        NamespaceString ns() const override {
            return NamespaceString(request().getDbName());
        }

        bool supportsWriteConcern() const override {
            return false;
        }

        ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel, bool) const final {
            return ReadConcernSupportResult::allSupportedAndDefaultPermitted();
        }

        void doCheckAuthorization(OperationContext* opCtx) const override {
            uassert(ErrorCodes::Unauthorized,
                    "Unauthorized",
                    AuthorizationSession::get(opCtx->getClient())
                        ->isAuthorizedForActionsOnResource(
                            ResourcePattern::forClusterResource(request().getDbName().tenantId()),
                            ActionType::internal));
        }
    };
};

MONGO_REGISTER_COMMAND(GenerateSortedIndexKeyRangesCommand).forShard();

}  // namespace
}  // namespace mongo::index_builds::primary_driven
