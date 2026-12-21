// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_service.h"

#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/logv2/log.h"

#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo {
namespace {

const auto serviceDecoration = ServiceContext::declareDecoration<std::unique_ptr<PSAMEService>>();
const ServiceContext::ConstructorActionRegisterer serviceConstructor(
    "PSAMEServiceConstructor",
    [](ServiceContext* serviceContext) {
        auto& queue = PSAMEQueue::get(serviceContext);
        auto executor = PSAMETaskExecutor::make(queue);
        auto worker = std::make_unique<PSAMEWorker>(serviceContext->getService(),
                                                    queue,
                                                    std::move(executor),
                                                    /*runnable=*/false);
        serviceDecoration(serviceContext) = std::make_unique<PSAMEService>(std::move(worker));
    },
    [](ServiceContext* serviceContext) {
        // Destroy the service and its worker while the queue decoration is still alive.
        serviceDecoration(serviceContext).reset();
    });
const ReplicaSetAwareServiceRegistry::Registerer<PSAMEService> serviceRegisterer(
    "PSAMEService", {"PSAMEServiceConstructor"});

}  // namespace

PSAMEService::PSAMEService(std::unique_ptr<PSAMEWorker> worker) : _worker(std::move(worker)) {
    tassert(13542009, "PSAMEService requires a worker", _worker);
}

PSAMEService::~PSAMEService() {
    onShutdown();
}

PSAMEService* PSAMEService::get(ServiceContext* serviceContext) {
    return serviceDecoration(serviceContext).get();
}

void PSAMEService::onStartup(OperationContext* opCtx) {
    std::lock_guard lk(_mutex);
    if (_started || _shutdown) {
        return;
    }
    auto* replCoord = repl::ReplicationCoordinator::get(opCtx);
    const bool standalone = !replCoord || !replCoord->getSettings().isReplSet();
    // Standalones start runnable; replica-set workers wait for onStepUpComplete().
    _worker->setRunnable(standalone);
    _worker->start();
    _started = true;
    LOGV2(13542011, "Started PSAME service", "standalone"_attr = standalone);
}

void PSAMEService::onShutdown() {
    std::lock_guard lk(_mutex);
    if (_shutdown) {
        return;
    }
    _shutdown = true;
    _worker->shutdown();
    _worker->join();
    LOGV2(13542012, "Stopped PSAME service");
}

void PSAMEService::onStepUpComplete(OperationContext*, long long) {
    std::lock_guard lk(_mutex);
    if (_shutdown) {
        return;
    }
    tassert(13542008, "PSAMEService must start its worker before stepup", _started);
    _worker->setRunnable(true);
}

void PSAMEService::onStepDown() {
    std::lock_guard lk(_mutex);
    if (_started && !_shutdown) {
        _worker->setRunnable(false);
    }
}

void PSAMEService::onRollbackBegin() {
    onStepDown();
}

void PSAMEService::onBecomeArbiter() {
    onStepDown();
}

}  // namespace mongo
