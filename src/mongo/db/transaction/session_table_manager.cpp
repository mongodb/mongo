// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_table_manager.h"

#include "mongo/db/server_options.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/transaction/session_table_feature_flag_gen.h"
#include "mongo/util/overloaded_visitor.h"

#include <memory>
#include <utility>
#include <variant>

namespace mongo {

namespace {

const auto sessionTableManagerDecoration = ServiceContext::declareDecoration<SessionTableManager>();

const ReplicaSetAwareServiceRegistry::Registerer<SessionTableManager> sessionTableManagerRegisterer(
    "SessionTableManager");

}  // namespace

SessionTableManager* SessionTableManager::get(ServiceContext* serviceContext) {
    return &sessionTableManagerDecoration(serviceContext);
}

bool SessionTableManager::isEnabled() {
    return feature_flags::gFeatureFlagAsyncSessionTablePersistence.isEnabled() &&
        // Not a shard or config server.
        serverGlobalParams.clusterRole.has(ClusterRole::None);
}

boost::optional<repl::OpTime> SessionTableManager::upsert(SessionTable::Record record) {
    return _table.upsert(std::move(record));
}

SessionTable::Record SessionTableManager::getRecord(const LogicalSessionId& lsid) const {
    return _table.get(lsid);
}

void SessionTableManager::installRecordUpdates(std::vector<SessionRecordUpdate> updates) {
    for (auto& update : updates) {
        std::visit(
            OverloadedVisitor{
                [&](SessionRecordReplace& replace) { _replace(std::move(replace.record)); },
            },
            update);
    }
}

void SessionTableManager::_replace(SessionTxnRecord record) {
    if (record.getState() == DurableTxnStateEnum::kPrepared && !record.getStartOpTime()) {
        // The session's entry for this transaction has its startOpTime: the inProgress record, or
        // the prepared record itself when a recovery replays the prepare.
        // TODO (SERVER-141343, SERVER-141344, SERVER-141345): Once rollback and each initial-sync
        // attempt clear the table before replaying, assert that an existing entry is this
        // transaction's inProgress record with a startOpTime.
        auto existing = _table.get(record.getSessionId());
        if (existing && existing->getTxnNum() == record.getTxnNum() && existing->getStartOpTime()) {
            record.setStartOpTime(existing->getStartOpTime());
        }
    }
    // A rejected upsert is expected for now: rollback and initial-sync retries replay older records
    // over entries that stay in the table.
    // TODO (SERVER-141343, SERVER-141344, SERVER-141345): Once rollback and each initial-sync
    // attempt clear the table before replaying, make a rejected upsert fatal, as the primary's
    // publish does.
    upsert(std::make_shared<const SessionTxnRecord>(std::move(record)));
}

}  // namespace mongo
