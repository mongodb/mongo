// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"
#include "mongo/db/extension/sdk/host_services.h"
#include "mongo/db/extension/sdk/negotiated_capability.h"
#include "mongo/db/extension/sdk/tests/sdk_test.h"
#include "mongo/db/extension/shared/extension_version.h"
#include "mongo/unittest/unittest.h"

namespace mongo::extension::sdk {
namespace {

const ::MongoExtensionHostServices* installedHostServices() {
    return HostServicesAPI::getInstance().get();
}

TEST(ScopedNegotiatedCapabilityTest, InstallsAndRestoresBoth) {
    ScopedNegotiatedCapability unnegotiated{CapabilityVersion::zeroCapability()};

    {
        ScopedNegotiatedCapability guard{CapabilityVersion::legacyCapability()};
        ASSERT_EQ(negotiatedCapabilityVersion(), CapabilityVersion::legacyCapability());
        ASSERT_EQ(installedHostServices(),
                  host_connector::getHostServices(CapabilityVersion::legacyCapability()));
    }

    ASSERT_EQ(negotiatedCapabilityVersion(), CapabilityVersion::zeroCapability());
    ASSERT_EQ(installedHostServices(), nullptr);
}

TEST(ScopedNegotiatedCapabilityTest, NestedGuardsRestoreInReverseOrder) {
    ScopedNegotiatedCapability unnegotiated{CapabilityVersion::zeroCapability()};

    {
        const CapabilityVersion outerCapability = CapabilityVersion::latestCapability();
        ScopedNegotiatedCapability outer{outerCapability};
        {
            const CapabilityVersion innerCapability = CapabilityVersion::legacyCapability();
            ScopedNegotiatedCapability inner{innerCapability};
            ASSERT_EQ(negotiatedCapabilityVersion(), innerCapability);
            ASSERT_EQ(installedHostServices(), host_connector::getHostServices(innerCapability));
        }
        ASSERT_EQ(negotiatedCapabilityVersion(), outerCapability);
        ASSERT_EQ(installedHostServices(), host_connector::getHostServices(outerCapability));
    }

    ASSERT_EQ(negotiatedCapabilityVersion(), CapabilityVersion::zeroCapability());
    ASSERT_EQ(installedHostServices(), nullptr);
}

TEST_F(SdkTest, FixtureRunsAtTestCapability) {
    ASSERT_EQ(negotiatedCapabilityVersion(), kTestCapability);
    ASSERT_EQ(installedHostServices(), host_connector::getHostServices(kTestCapability));
}

}  // namespace
}  // namespace mongo::extension::sdk
