// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"
#include "mongo/util/periodic_runner.h"

#include <memory>
#include <vector>

namespace mongo {

namespace [[MONGO_MOD_FILE_PRIVATE]] periodic_runner_detail {

class MockPeriodicJob : public PeriodicRunner::ControllableJob {
public:
    explicit MockPeriodicJob(PeriodicRunner::PeriodicJob job);

    void start() override;
    void pause() override;
    void resume() override;
    void stop() override;

    Milliseconds getPeriod() const override;
    void setPeriod(Milliseconds period) override;

    void run(Client* client);

    bool isStarted() const {
        return _started;
    }

private:
    PeriodicRunner::PeriodicJob _job;
    bool _started = false;
};

}  // namespace periodic_runner_detail

class [[MONGO_MOD_PUBLIC]] MockPeriodicRunner : public PeriodicRunner {
public:
    JobAnchor makeJob(PeriodicJob job) override;

    /** Runs every job that is currently started. */
    void run(Client* client);

private:
    std::vector<std::shared_ptr<periodic_runner_detail::MockPeriodicJob>> _jobs;
};

}  // namespace mongo
