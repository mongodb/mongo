// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/util/mock_periodic_runner.h"

#include "mongo/unittest/unittest.h"

#include <vector>

namespace mongo {
namespace {

PeriodicRunner::PeriodicJob makeTestJob(PeriodicRunner::Job fn) {
    return {"test", std::move(fn), Milliseconds{1}, false /* isKillableByStepdown */};
}

TEST(MockPeriodicRunnerTest, RunsOnlyStartedJobs) {
    MockPeriodicRunner runner;
    int a = 0, b = 0;
    auto jobA = runner.makeJob(makeTestJob([&](Client*) { ++a; }));
    auto jobB = runner.makeJob(makeTestJob([&](Client*) { ++b; }));
    jobA.start();
    runner.run(nullptr);
    ASSERT_EQ(a, 1);
    ASSERT_EQ(b, 0);

    jobB.start();
    jobA.stop();
    runner.run(nullptr);
    ASSERT_EQ(a, 1);
    ASSERT_EQ(b, 1);
}

TEST(MockPeriodicRunnerTest, JobMadeDuringRunWaitsForNextRun) {
    MockPeriodicRunner runner;
    std::vector<PeriodicRunner::JobAnchor> anchors;
    int outer = 0, inner = 0;
    // Make enough jobs from the callback to force the container to grow.
    auto first = runner.makeJob(makeTestJob([&](Client*) {
        ++outer;
        for (int i = 0; i < 100; ++i) {
            anchors.push_back(runner.makeJob(makeTestJob([&](Client*) { ++inner; })));
            anchors.back().start();
        }
    }));
    first.start();

    runner.run(nullptr);
    ASSERT_EQ(outer, 1);
    ASSERT_EQ(inner, 0);

    runner.run(nullptr);
    ASSERT_EQ(outer, 2);
    ASSERT_EQ(inner, 100);
}

}  // namespace
}  // namespace mongo
