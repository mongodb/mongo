// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/util/mock_periodic_runner.h"

namespace mongo {

namespace periodic_runner_detail {

MockPeriodicJob::MockPeriodicJob(PeriodicRunner::PeriodicJob job) : _job(std::move(job)) {}

void MockPeriodicJob::start() {
    _started = true;
}

void MockPeriodicJob::pause() {}

void MockPeriodicJob::resume() {}

void MockPeriodicJob::stop() {
    _started = false;
}

Milliseconds MockPeriodicJob::getPeriod() const {
    return _job.interval;
}

void MockPeriodicJob::setPeriod(Milliseconds period) {
    _job.interval = period;
}

void MockPeriodicJob::run(Client* client) {
    _job.job(client);
}

}  // namespace periodic_runner_detail

PeriodicRunner::JobAnchor MockPeriodicRunner::makeJob(PeriodicJob job) {
    auto mockJob = std::make_shared<periodic_runner_detail::MockPeriodicJob>(std::move(job));
    _jobs.push_back(mockJob);
    return JobAnchor{std::move(mockJob)};
}

void MockPeriodicRunner::run(Client* client) {
    invariant(!_jobs.empty());
    // Jobs made by a running job wait for the next call.
    auto n = _jobs.size();
    for (size_t i = 0; i < n; ++i) {
        auto& job = _jobs[i];
        if (job->isStarted()) {
            job->run(client);
        }
    }
}

}  // namespace mongo
