// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"

#include "mongo/db/extension/host_connector/adapter/logger_adapter.h"
#include "mongo/db/extension/shared/tests/negotiable_versions.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/scopeguard.h"

namespace mongo::extension::host_connector {
namespace {

// The behavior of the individual services is covered by HostServicesTest (host_services_test.cpp),
// which runs at the latest version. These tests pin down the per-version plumbing, at every
// negotiable version.
template <typename Version>
class HostServicesAdapterTypedTest : public unittest::Test {};
TYPED_TEST_SUITE(HostServicesAdapterTypedTest, NegotiableVersions);

TYPED_TEST(HostServicesAdapterTypedTest, vendsItsOwnInstance) {
    constexpr uint32_t kPacked = TypeParam::value;
    const auto capability = CapabilityVersion::fromPackedValue(kPacked);

    auto* const vended = getHostServices(capability);
    ASSERT_TRUE(vended == HostServicesAdapter<kPacked>::getInstancePtrForTest())
        << capability.toString();
    ASSERT_TRUE(vended == getHostServices(capability)) << capability.toString();
}

TYPED_TEST(HostServicesAdapterTypedTest, vendsTheLoggerForItsOwnVersion) {
    constexpr uint32_t kPacked = TypeParam::value;
    const auto capability = CapabilityVersion::fromPackedValue(kPacked);

    // get_logger takes no 'self', so the version it vends the logger for can only come from the
    // instantiation. A HostServices for version V must hand out the Logger for version V.
    auto* const services = getHostServices(capability);
    ASSERT_TRUE(services->vtable->get_logger() == LoggerAdapter<kPacked>::getInstancePtrForTest())
        << capability.toString();
}

TYPED_TEST(HostServicesAdapterTypedTest, marksIdleThreadBlockAtItsOwnVersion) {
    constexpr uint32_t kPacked = TypeParam::value;
    const auto capability = CapabilityVersion::fromPackedValue(kPacked);

    auto* const services = getHostServices(capability);
    ::MongoExtensionIdleThreadBlock* block = nullptr;
    invokeCAndConvertStatusToException(
        [&] { return services->vtable->mark_idle_thread_block(&block, "test"); }, capability);
    ASSERT_TRUE(block != nullptr) << capability.toString();
    ScopeGuard destroyBlock([&] { block->vtable->destroy(block); });
    ASSERT_TRUE(static_cast<IdleThreadBlockAdapter*>(block)->getCapabilityVersion() == capability)
        << capability.toString();
}

}  // namespace
}  // namespace mongo::extension::host_connector
