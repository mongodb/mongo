// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"
#include "mongo/db/extension/sdk/host_services.h"
#include "mongo/db/extension/sdk/negotiated_capability.h"
#include "mongo/db/extension/shared/extension_version.h"
#include "mongo/db/extension/shared/handle/handle.h"
#include "mongo/unittest/unittest.h"

namespace mongo::extension::sdk {

/**
 * Test-only RAII guard that simulates loading an extension at 'capability' for the lifetime of the
 * guard, then puts back whatever was there before.
 *
 * SDK adapters and handles read the negotiated capability version from the library-wide static in
 * negotiated_capability.h and route assertions through the HostServices handle, both of which
 * production code only ever sets from get_mongodb_extension(). A unit test never loads an
 * extension, so without intervention its SDK objects observe the zero "not yet negotiated"
 * capability and an unset HostServices: status conversions tassert, and inside a noexcept C API
 * trampoline that terminates the process.
 *
 * Passing CapabilityVersion::zeroCapability() puts the process back in that unnegotiated state:
 * zero is not a negotiable version, so there is no HostServices instance for it, and the guard
 * installs a null handle instead.
 *
 * The guard installs both pieces of state together, through setHostServicesForTest, and restores
 * both together, so they never disagree. Guards nest: each restores exactly what it replaced, which
 * lets a test temporarily run part of its body at another version. Not copyable or movable, so
 * restoration always happens in reverse order of installation.
 */
class ScopedNegotiatedCapability {
public:
    explicit ScopedNegotiatedCapability(const CapabilityVersion& capability)
        : _previousCapability(negotiatedCapabilityVersion()),
          _previousHostServices(HostServicesAPI::getInstance()) {
        HostServicesAPI::setHostServicesForTest(capability == CapabilityVersion::zeroCapability()
                                                    ? nullptr
                                                    : host_connector::getHostServices(capability),
                                                capability);
    }

    ~ScopedNegotiatedCapability() {
        HostServicesAPI::setHostServicesForTest(_previousHostServices.get(), _previousCapability);
    }

    ScopedNegotiatedCapability(const ScopedNegotiatedCapability&) = delete;
    ScopedNegotiatedCapability& operator=(const ScopedNegotiatedCapability&) = delete;

private:
    const CapabilityVersion _previousCapability;
    const UnownedHandle<const ::MongoExtensionHostServices> _previousHostServices;
};

/**
 * Base fixture for SDK unit tests. Runs every test as if an extension had been loaded at
 * kTestCapability, and restores the previous state once the test's fixture is destroyed, so every
 * test in the binary is self-sufficient regardless of execution order or gtest filtering.
 *
 * Host-side fixtures that cannot derive from SdkTest get the same behavior by declaring a
 * ScopedNegotiatedCapability as their first data member.
 */
class SdkTest : public unittest::Test {
public:
    static constexpr CapabilityVersion kTestCapability = CapabilityVersion::latestCapability();

private:
    ScopedNegotiatedCapability _negotiatedCapability{kTestCapability};
};

}  // namespace mongo::extension::sdk
