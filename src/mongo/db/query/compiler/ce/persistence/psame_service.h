// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/ce/persistence/psame_worker.h"
#include "mongo/db/repl/replica_set_aware_service.h"
#include "mongo/util/modules.h"

#include <memory>
#include <mutex>
#include <string>

namespace mongo {

/**
 * Manages the PSAME worker across startup, shutdown, and replication state changes.
 */
class [[MONGO_MOD_PUBLIC]] PSAMEService : public ReplicaSetAwareService<PSAMEService> {
public:
    explicit PSAMEService(std::unique_ptr<PSAMEWorker> worker);
    ~PSAMEService() override;

    static PSAMEService* get(ServiceContext* serviceContext);

    void onStartup(OperationContext* opCtx) final;
    // Permanently stops the worker and closes its queue.
    void onShutdown() final;
    void onStepUpComplete(OperationContext* opCtx, long long term) final;
    // Pauses execution without closing the queue.
    void onStepDown() final;
    void onRollbackBegin() final;
    void onBecomeArbiter() final;

    void onStepUpBegin(OperationContext*, long long) final {}
    void onSetCurrentConfig(OperationContext*) final {}
    void onConsistentDataAvailable(OperationContext*, bool, bool) final {}

    std::string getServiceName() const final {
        return "PSAMEService";
    }

private:
    std::mutex _mutex;
    bool _started = false;
    bool _shutdown = false;
    const std::unique_ptr<PSAMEWorker> _worker;
};

}  // namespace mongo
