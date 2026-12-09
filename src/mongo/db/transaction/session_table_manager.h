// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/operation_context.h"
#include "mongo/db/repl/replica_set_aware_service.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/transaction/session_table.h"

#include <string>

namespace mongo {

/**
 * Owns the in-memory session table for the life of the process. The table is not cleared when the
 * storage engine restarts; only server shutdown ends it.
 */
class [[MONGO_MOD_PUBLIC]] SessionTableManager
    : public ReplicaSetAwareService<SessionTableManager> {
public:
    static SessionTableManager* get(ServiceContext* serviceContext);

    /**
     * Installs `record` as its session's entry unless the entry holds a record with a later
     * lastWriteOpTime. A record with the same lastWriteOpTime replaces the entry. Returns
     * boost::none if `record` was installed, otherwise returns the `lastWriteOpTime` of the
     * resident entry.
     */
    boost::optional<repl::OpTime> upsert(SessionTable::Record record);

    /**
     * Returns the entry for 'lsid', or nullptr if there is none.
     */
    SessionTable::Record getRecord(const LogicalSessionId& lsid) const;

    std::string getServiceName() const final {
        return "SessionTableManager";
    }

    void onStartup(OperationContext*) final {}
    void onSetCurrentConfig(OperationContext*) final {}
    void onConsistentDataAvailable(OperationContext*, bool, bool) final {}
    void onShutdown() final {}
    void onStepUpBegin(OperationContext*, long long) final {}
    void onStepUpComplete(OperationContext*, long long) final {}
    void onStepDown() final {}
    void onRollbackBegin() final {}
    void onBecomeArbiter() final {}

private:
    SessionTable _table;
};

}  // namespace mongo
