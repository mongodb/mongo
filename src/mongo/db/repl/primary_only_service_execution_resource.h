// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/service_context.h"
#include "mongo/executor/scoped_task_executor.h"
#include "mongo/executor/task_executor.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/duration.h"
#include "mongo/util/future.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace mongo {
namespace repl {

class [[MONGO_MOD_PUBLIC]] PrimaryOnlyServiceExecutionResource {
public:
    // Must stay unique while an instance runs and until its executor is torn down; a reused key
    // would hand a new instance the previous instance's executor.
    using InstanceKey = uint64_t;

    struct Options {
        ServiceContext* serviceContext;
        std::string serviceName;
        size_t minThreads;
        size_t maxThreads;
        Milliseconds maxIdleThreadAge;
        std::function<void(const std::string&)> onCreateThread;
    };

    virtual ~PrimaryOnlyServiceExecutionResource() = default;

    virtual void startup(Options options) = 0;

    virtual void shutdown() = 0;

    virtual void onStepUp() = 0;

    virtual void onStepDown() = 0;

    virtual void joinInstances() = 0;

    virtual std::shared_ptr<executor::ScopedTaskExecutor> getInstanceExecutor(
        InstanceKey key, std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor) = 0;

    virtual std::shared_ptr<executor::TaskExecutor> getBaseExecutor() const = 0;

    virtual SemiFuture<void> wrapInstanceRun(InstanceKey key, SemiFuture<void> runFuture) = 0;

    // Gives up the private executor of an instance that has finished its active work but keeps
    // running, for example while it waits out a quiesce period. The number of private executors is
    // only bounded by the number of instances doing active work, so an instance that is merely
    // waiting must not hold one. Returns the executor the instance should use from here on.
    virtual std::shared_ptr<executor::ScopedTaskExecutor> releaseInstanceExecutor(
        std::shared_ptr<executor::ScopedTaskExecutor> instanceExecutor) = 0;
};

class SinglePoolExecutionResource : public PrimaryOnlyServiceExecutionResource {
public:
    void startup(Options options) override;

    void shutdown() override;

    void onStepUp() override;

    void onStepDown() override;

    void joinInstances() override;

    std::shared_ptr<executor::ScopedTaskExecutor> getInstanceExecutor(
        InstanceKey key, std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor) override;

    std::shared_ptr<executor::TaskExecutor> getBaseExecutor() const override;

    SemiFuture<void> wrapInstanceRun(InstanceKey key, SemiFuture<void> runFuture) override;

    std::shared_ptr<executor::ScopedTaskExecutor> releaseInstanceExecutor(
        std::shared_ptr<executor::ScopedTaskExecutor> instanceExecutor) override;

protected:
    const Options& options() const {
        return _options;
    }

private:
    Options _options;

    std::shared_ptr<executor::TaskExecutor> _executor;
};

class [[MONGO_MOD_PUBLIC]] PerInstanceExecutionResource : public SinglePoolExecutionResource {
public:
    explicit PerInstanceExecutionResource(size_t maxThreadsPerInstance);

    void shutdown() override;

    void onStepUp() override;

    void onStepDown() override;

    void joinInstances() override;

    std::shared_ptr<executor::ScopedTaskExecutor> getInstanceExecutor(
        InstanceKey key, std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor) override;

    SemiFuture<void> wrapInstanceRun(InstanceKey key, SemiFuture<void> runFuture) override;

    std::shared_ptr<executor::ScopedTaskExecutor> releaseInstanceExecutor(
        std::shared_ptr<executor::ScopedTaskExecutor> instanceExecutor) override;

private:
    struct InstancePool {
        std::shared_ptr<executor::ThreadPoolTaskExecutor> pool;
        std::shared_ptr<executor::ScopedTaskExecutor> scoped;
        std::shared_ptr<executor::ScopedTaskExecutor> serviceExecutor;
    };

    InstancePool _makeInstancePool() const;

    ExecutorFuture<void> _onInstanceDone(InstanceKey key);

    const size_t _maxThreadsPerInstance;

    std::mutex _instancesMutex;
    stdx::condition_variable _teardownsDoneCV;
    bool _active = false;
    size_t _inFlightTeardowns = 0;
    stdx::unordered_map<InstanceKey, InstancePool> _instances;
};

}  // namespace repl
}  // namespace mongo
