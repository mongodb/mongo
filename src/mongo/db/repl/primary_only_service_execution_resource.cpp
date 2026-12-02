// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/primary_only_service_execution_resource.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/db/topology/vector_clock/vector_clock_metadata_hook.h"
#include "mongo/executor/network_interface_factory.h"
#include "mongo/rpc/metadata/egress_metadata_hook_list.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/thread_pool.h"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

namespace mongo {
namespace repl {

namespace {
std::unique_ptr<rpc::EgressMetadataHookList> makeEgressMetadataHookList(
    ServiceContext* serviceContext) {
    auto hookList = std::make_unique<rpc::EgressMetadataHookList>();
    hookList->addHook(std::make_unique<rpc::VectorClockMetadataHook>(serviceContext));
    return hookList;
}

std::shared_ptr<executor::ThreadPoolTaskExecutor> makeStartedExecutor(
    const PrimaryOnlyServiceExecutionResource::Options& options,
    std::string_view infix,
    ThreadPool::Options poolOptions) {
    poolOptions.poolName = fmt::format("{}{}ThreadPool", options.serviceName, infix);
    poolOptions.threadNamePrefix = fmt::format("{}{}-", options.serviceName, infix);
    poolOptions.onCreateThread = options.onCreateThread;
    auto pool = executor::ThreadPoolTaskExecutor::create(
        ThreadPool::make(std::move(poolOptions)),
        executor::makeNetworkInterface(
            fmt::format("{}{}Network", options.serviceName, infix),
            {.metadataHook = makeEgressMetadataHookList(options.serviceContext)}));
    pool->startup();
    return pool;
}

}  // namespace

void SinglePoolExecutionResource::startup(Options options) {
    _options = std::move(options);
    _executor = makeStartedExecutor(_options,
                                    "",
                                    {
                                        .minThreads = _options.minThreads,
                                        .maxThreads = _options.maxThreads,
                                        .maxIdleThreadAge = _options.maxIdleThreadAge,
                                    });
}

void SinglePoolExecutionResource::shutdown() {
    _executor->shutdown();
    _executor->join();
}

void SinglePoolExecutionResource::onStepUp() {}

void SinglePoolExecutionResource::onStepDown() {}

void SinglePoolExecutionResource::joinInstances() {}

std::shared_ptr<executor::ScopedTaskExecutor> SinglePoolExecutionResource::getInstanceExecutor(
    InstanceKey, std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor) {
    return serviceExecutor;
}

std::shared_ptr<executor::TaskExecutor> SinglePoolExecutionResource::getBaseExecutor() const {
    return _executor;
}

SemiFuture<void> SinglePoolExecutionResource::wrapInstanceRun(InstanceKey,
                                                              SemiFuture<void> runFuture) {
    return runFuture;
}

std::shared_ptr<executor::ScopedTaskExecutor> SinglePoolExecutionResource::releaseInstanceExecutor(
    std::shared_ptr<executor::ScopedTaskExecutor> instanceExecutor) {
    return instanceExecutor;
}

PerInstanceExecutionResource::PerInstanceExecutionResource(size_t maxThreadsPerInstance)
    : _maxThreadsPerInstance(maxThreadsPerInstance) {}

PerInstanceExecutionResource::InstancePool PerInstanceExecutionResource::_makeInstancePool() const {
    const auto& serviceName = options().serviceName;
    auto pool = makeStartedExecutor(
        options(), "Instance", {.minThreads = 0, .maxThreads = _maxThreadsPerInstance});

    auto scoped = std::make_shared<executor::ScopedTaskExecutor>(
        pool,
        Status(ErrorCodes::CallbackCanceled,
               fmt::format("{} instance executor shut down", serviceName)));
    return {std::move(pool), std::move(scoped)};
}

void PerInstanceExecutionResource::onStepUp() {
    std::lock_guard lk(_instancesMutex);
    _active = true;
}

void PerInstanceExecutionResource::onStepDown() {
    std::vector<std::shared_ptr<executor::ScopedTaskExecutor>> scopedExecutors;
    {
        std::lock_guard lk(_instancesMutex);
        _active = false;
        for (auto& [key, instancePool] : _instances) {
            scopedExecutors.push_back(instancePool.scoped);
        }
    }
    for (auto& scoped : scopedExecutors) {
        (*scoped)->shutdown();
    }
}

void PerInstanceExecutionResource::joinInstances() {
    std::unique_lock lk(_instancesMutex);
    _teardownsDoneCV.wait(lk, [this] { return _instances.empty() && _inFlightTeardowns == 0; });
}

std::shared_ptr<executor::ScopedTaskExecutor> PerInstanceExecutionResource::getInstanceExecutor(
    InstanceKey key, std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor) {
    auto created = _makeInstancePool();
    created.serviceExecutor = serviceExecutor;
    bool active;
    {
        std::lock_guard lk(_instancesMutex);
        auto [it, inserted] = _instances.try_emplace(key, created);
        invariant(inserted);
        active = _active;
    }
    if (!active || (*serviceExecutor)->isShuttingDown()) {
        (*created.scoped)->shutdown();
    }
    return created.scoped;
}

SemiFuture<void> PerInstanceExecutionResource::wrapInstanceRun(InstanceKey key,
                                                               SemiFuture<void> runFuture) {
    return std::move(runFuture)
        .thenRunOn(getBaseExecutor())
        .onCompletion([this, key](Status status) {
            return _onInstanceDone(key).onCompletion([status](Status) { return status; });
        })
        .semi();
}

std::shared_ptr<executor::ScopedTaskExecutor> PerInstanceExecutionResource::releaseInstanceExecutor(
    std::shared_ptr<executor::ScopedTaskExecutor> instanceExecutor) {
    InstanceKey key;
    std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor;
    {
        std::lock_guard lk(_instancesMutex);
        auto it = std::ranges::find_if(
            _instances, [&](const auto& entry) { return entry.second.scoped == instanceExecutor; });
        if (it == _instances.end()) {
            return instanceExecutor;
        }
        key = it->first;
        serviceExecutor = it->second.serviceExecutor;
    }

    _onInstanceDone(key).getAsync([](Status) {});
    return serviceExecutor;
}

ExecutorFuture<void> PerInstanceExecutionResource::_onInstanceDone(InstanceKey key) {
    InstancePool instancePool;
    {
        std::lock_guard lk(_instancesMutex);
        auto it = _instances.find(key);
        if (it == _instances.end()) {
            // shutdown() already tore down this entry's pool; a released run can finish after that.
            return ExecutorFuture<void>(getBaseExecutor(), Status::OK());
        }
        instancePool = std::move(it->second);
        _instances.erase(it);
        ++_inFlightTeardowns;
    }

    (*instancePool.scoped)->shutdown();
    return (*instancePool.scoped)
        ->joinAsync()
        .thenRunOn(getBaseExecutor())
        .onCompletion([this, instancePool](Status) {
            instancePool.pool->shutdown();
            instancePool.pool->join();
            std::lock_guard lk(_instancesMutex);
            if (--_inFlightTeardowns == 0) {
                _teardownsDoneCV.notify_all();
            }
        });
}

void PerInstanceExecutionResource::shutdown() {
    std::vector<InstancePool> remaining;
    {
        std::lock_guard lk(_instancesMutex);
        _active = false;
        for (auto& [key, instancePool] : _instances) {
            remaining.push_back(std::move(instancePool));
        }
        _instances.clear();
    }
    for (auto& instancePool : remaining) {
        (*instancePool.scoped)->shutdown();
        instancePool.pool->shutdown();
        instancePool.pool->join();
    }

    {
        std::unique_lock lk(_instancesMutex);
        _teardownsDoneCV.wait(lk, [this] { return _inFlightTeardowns == 0; });
        _teardownsDoneCV.notify_all();
    }

    SinglePoolExecutionResource::shutdown();
}

}  // namespace repl
}  // namespace mongo
