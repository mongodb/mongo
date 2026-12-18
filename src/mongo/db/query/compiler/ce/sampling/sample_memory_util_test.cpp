// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/sample_memory_util.h"

#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <limits>

namespace mongo::ce {
namespace {

class SampleMemoryTest : public ServiceContextTest {};

TEST_F(SampleMemoryTest, ChargesTheOperation) {
    unittest::ServerParameterGuard memoryTracking{"featureFlagQueryMemoryTracking", true};
    const auto opCtx = makeOperationContext();
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx.get());
    const int64_t before = opTracker->inUseTrackedMemoryBytes();
    {
        SimpleMemoryUsageToken token = chargeSampleMemory(opCtx.get(), 1000);
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes() - before, 1000);
        chargeSampleMemory(opCtx.get(), token, 500);
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes() - before, 1500);
    }
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), before);
}

TEST_F(SampleMemoryTest, OverTheLimitLogsOnce) {
    unittest::ServerParameterGuard memoryTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard limit{"internalQueryMaxMemoryUsageBytesPerOperation", 1024};
    const auto opCtx = makeOperationContext();
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx.get());
    const int64_t before = opTracker->inUseTrackedMemoryBytes();
    unittest::LogCaptureGuard logs;
    {
        SimpleMemoryUsageToken token = chargeSampleMemory(opCtx.get(), 1000);
        ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 0);
        // Going over the limit logs, but every charge is still tracked.
        chargeSampleMemory(opCtx.get(), token, 1000);
        SimpleMemoryUsageToken other = chargeSampleMemory(opCtx.get(), 1000);
        chargeSampleMemory(opCtx.get(), other, 1000);
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes() - before, 4000);
        ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 1);
    }
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), before);
}

TEST_F(SampleMemoryTest, ChargesTheMaxInt64) {
    unittest::ServerParameterGuard memoryTracking{"featureFlagQueryMemoryTracking", true};
    unittest::ServerParameterGuard limit{"internalQueryMaxMemoryUsageBytesPerOperation",
                                         std::numeric_limits<int64_t>::max()};
    const auto opCtx = makeOperationContext();
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx.get());
    // The tracker's own counter would overflow if anything else were already charged.
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), 0);
    {
        SimpleMemoryUsageToken token =
            chargeSampleMemory(opCtx.get(), std::numeric_limits<int64_t>::max());
        ASSERT_EQUALS(token.getCurrentMemoryUsageBytes(), std::numeric_limits<int64_t>::max());
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), std::numeric_limits<int64_t>::max());
    }
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), 0);
}

TEST_F(SampleMemoryTest, ChargesNothingWithoutQueryMemoryTracking) {
    unittest::ServerParameterGuard memoryTracking{"featureFlagQueryMemoryTracking", false};
    const auto opCtx = makeOperationContext();
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx.get());
    SimpleMemoryUsageToken token = chargeSampleMemory(opCtx.get(), 1000);
    ASSERT_EQ(token.tracker(), nullptr);
    chargeSampleMemory(opCtx.get(), token, 1000);
    ASSERT_EQ(token.tracker(), nullptr);
    ASSERT_EQUALS(token.getCurrentMemoryUsageBytes(), 0);
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), 0);
}

DEATH_TEST(SampleMemoryDeathTest, ChargingWithoutAnOperationFails, "13839300") {
    static_cast<void>(chargeSampleMemory(nullptr, 1000));
}

DEATH_TEST(SampleMemoryDeathTest, AddingToAChargeWithoutAnOperationFails, "13839301") {
    SimpleMemoryUsageToken token;
    chargeSampleMemory(nullptr, token, 1000);
}

}  // namespace
}  // namespace mongo::ce
