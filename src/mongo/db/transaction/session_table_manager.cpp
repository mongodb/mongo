// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_table_manager.h"

namespace mongo {

namespace {

const auto sessionTableManagerDecoration = ServiceContext::declareDecoration<SessionTableManager>();

const ReplicaSetAwareServiceRegistry::Registerer<SessionTableManager> sessionTableManagerRegisterer(
    "SessionTableManager");

}  // namespace

SessionTableManager* SessionTableManager::get(ServiceContext* serviceContext) {
    return &sessionTableManagerDecoration(serviceContext);
}

boost::optional<repl::OpTime> SessionTableManager::upsert(SessionTable::Record record) {
    return _table.upsert(std::move(record));
}

SessionTable::Record SessionTableManager::getRecord(const LogicalSessionId& lsid) const {
    return _table.get(lsid);
}

}  // namespace mongo
