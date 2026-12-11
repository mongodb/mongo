// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/operation_id.h"

#include "mongo/db/client.h"
#include "mongo/db/operation_id_parameters_gen.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/tick_source_mock.h"

#include <vector>

namespace mongo {
namespace {

class OpIdPoolTest : public ClockSourceMockServiceContextTest {};

// Fixture for tests that exercise a non-default operationIdLeaseSize.
class OpIdPoolCustomLeaseSizeTest : public ClockSourceMockServiceContextTest {
    void setUp() override {
        // The OperationIdManager is constructed as a ServiceContext decoration, so the parameter
        // must be set before the base fixture builds the ServiceContext.
        unittest::ServerParameterGuard leaseSizeGuard("operationIdLeaseSize", 2048);
        ClockSourceMockServiceContextTest::setUp();
    }
};

// The default lease size that the manager is constructed with for OpIdPoolTest fixtures.
size_t defaultLeaseSize() {
    return static_cast<size_t>(gOperationIdLeaseSize);
}

TEST(OperationIdServerParameterDefaults, DefaultParameterValues) {
    ASSERT_EQ(gOperationIdLeaseSize, 1024);
    ASSERT_FALSE(gAllowReusingOperationIds.load());
    ASSERT_EQ(gOperationIdReuseWaitPeriodSecs.load(), 3600);
}

TEST_F(OpIdPoolTest, CanIssueId) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto client = getClient();

    ASSERT_EQ(manager.issueForClient(client), 0);
}

TEST_F(OpIdPoolTest, IssueForTwoClients) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto client = getClient();

    ASSERT_EQ(manager.issueForClient(client), 0);

    auto client2 = getService()->makeClient("test");
    ASSERT_EQ(manager.issueForClient(client2.get()), defaultLeaseSize());
}

TEST_F(OpIdPoolTest, RenewsWhenExhaustedLease) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto client = getClient();

    for (size_t i = 0; i < defaultLeaseSize(); i++) {
        ASSERT_EQ(manager.issueForClient(client), i);
    }

    // Add another client with a new lease in, so that the first client's call to issueId after
    // renewing its lease will only succeed if it is truly issuing from the new lease (and not
    // succeeding because _usedIds + 1 = leaseSize).
    auto client2 = getService()->makeClient("test");
    ASSERT_EQ(manager.issueForClient(client2.get()), defaultLeaseSize());

    ASSERT_EQ(manager.issueForClient(client), defaultLeaseSize() * 2);
}

TEST_F(OpIdPoolTest, LeasePoolLoopsBackAround) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());

    // Set a very large lease size so that we quickly run out of leases.
    const size_t maxNumClients = 8;
    const size_t leaseSize = (std::numeric_limits<OperationId>::max() / maxNumClients) + 1;
    manager.setLeaseSize_forTest(leaseSize);

    // Exhaust initial leases.
    for (size_t i = 0; i < maxNumClients - 1; i++) {
        auto tempClient = getService()->makeClient("test");
        ASSERT_EQ(manager.issueForClient(tempClient.get()), i * leaseSize);
    }

    // When we renew the leases, they should pop off the _released queue, which has been populated
    // by deleted client's leases.
    auto tempClient = getService()->makeClient("test");
    ASSERT_EQ(manager.issueForClient(tempClient.get()), 0);
}

TEST_F(OpIdPoolCustomLeaseSizeTest, LeaseSizeParameterIsHonored) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());

    auto client = getService()->makeClient("client");
    ASSERT_EQ(manager.issueForClient(client.get()), 0);

    // The second client's lease starts at the configured lease size, not the default.
    auto client2 = getService()->makeClient("client2");
    ASSERT_EQ(manager.issueForClient(client2.get()), 2048);

    // The first client renews onto a fresh lease once it exhausts its 2048 ids.
    for (size_t i = 1; i < 2048; i++) {
        ASSERT_EQ(manager.issueForClient(client.get()), i);
    }
    ASSERT_EQ(manager.issueForClient(client.get()), 4096);
}

TEST_F(OpIdPoolTest, DoesNotReuseReleasedLeaseWhenReuseDisabled) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto* tickSource =
        checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    const size_t leaseSize = defaultLeaseSize();

    // Issue and then release a lease by destroying the client that holds it.
    {
        auto client = getService()->makeClient("client");
        ASSERT_EQ(manager.issueForClient(client.get()), 0);
    }

    // With OperationId reuse disabled (the default), the released lease is not reused even after a
    // long time passes, as long as fresh OperationIds remain available.
    unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", false);
    tickSource->advance(duration_cast<Milliseconds>(Seconds(10 * 3600)));
    auto client2 = getService()->makeClient("client2");
    ASSERT_EQ(manager.issueForClient(client2.get()), leaseSize);
}

TEST_F(OpIdPoolTest, ReleasedWhileDisabledBecomesReusableOnceEnabled) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto* tickSource =
        checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    const size_t leaseSize = defaultLeaseSize();

    // Issue and then release a lease while reuse is disabled.
    {
        unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", false);
        auto client = getService()->makeClient("client");
        ASSERT_EQ(manager.issueForClient(client.get()), 0);
    }

    // Advance the tick source to make the release lease reusable.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(2 * 3600)));

    // We should reuse the id after enabling reuse.
    unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", true);
    auto client2 = getService()->makeClient("client2");
    ASSERT_EQ(manager.issueForClient(client2.get()), 0);

    // The next client gets a brand new lease since the reused one was consumed.
    auto client3 = getService()->makeClient("client3");
    ASSERT_EQ(manager.issueForClient(client3.get()), leaseSize);
}

TEST_F(OpIdPoolTest, ReusesReleasedLeaseAfterExpiration) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", true);
    auto* tickSource =
        checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    const size_t leaseSize = defaultLeaseSize();

    // Issue and then release a lease by destroying the client that holds it.
    {
        auto client = getService()->makeClient("client");
        ASSERT_EQ(manager.issueForClient(client.get()), 0);
    }

    // The released lease has not expired yet, so a new client gets a fresh lease.
    auto client2 = getService()->makeClient("client2");
    ASSERT_EQ(manager.issueForClient(client2.get()), leaseSize);

    // Once the released lease expires, a new client reuses it instead of getting a fresh one.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(3600)));
    auto client3 = getService()->makeClient("client3");
    ASSERT_EQ(manager.issueForClient(client3.get()), 0);
}

TEST_F(OpIdPoolTest, CanIssueNewLeasesAfterReuse) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", true);
    auto* tickSource =
        checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    const size_t leaseSize = defaultLeaseSize();

    // Issue and then release a lease by destroying the client that holds it.
    {
        auto client = getService()->makeClient("client");
        ASSERT_EQ(manager.issueForClient(client.get()), 0);
    }

    // Expire the released lease so that the next client reuses it.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(3600)));
    auto client2 = getService()->makeClient("client2");
    ASSERT_EQ(manager.issueForClient(client2.get()), 0);

    // With no released leases left, a new client gets a brand new lease.
    auto client3 = getService()->makeClient("client3");
    ASSERT_EQ(manager.issueForClient(client3.get()), leaseSize);

    // Both clients continue issuing sequential ids from their own leases.
    ASSERT_EQ(manager.issueForClient(client2.get()), 1);
    ASSERT_EQ(manager.issueForClient(client3.get()), leaseSize + 1);
}

TEST_F(OpIdPoolTest, ReusesExpiredLeasesInReleaseOrder) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", true);
    auto* tickSource =
        checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    const size_t leaseSize = defaultLeaseSize();

    // Release two leases by destroying the clients that hold them, in issue order.
    {
        auto client1 = getService()->makeClient("client1");
        ASSERT_EQ(manager.issueForClient(client1.get()), 0);
    }
    {
        auto client2 = getService()->makeClient("client2");
        ASSERT_EQ(manager.issueForClient(client2.get()), leaseSize);
    }

    // Once both released leases have expired, they are reused in the order they were released.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(3600)));
    auto client3 = getService()->makeClient("client3");
    ASSERT_EQ(manager.issueForClient(client3.get()), 0);
    auto client4 = getService()->makeClient("client4");
    ASSERT_EQ(manager.issueForClient(client4.get()), leaseSize);
}

TEST_F(OpIdPoolTest, HonorsConfiguredReuseWaitPeriod) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto* tickSource =
        checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    const size_t leaseSize = defaultLeaseSize();

    // Configure a wait period longer than the 1 hour default.
    unittest::ServerParameterGuard reuseGuard("allowReusingOperationIds", true);
    unittest::ServerParameterGuard waitPeriodGuard("operationIdReuseWaitPeriodSecs", 2 * 3600);

    // Issue and then release a lease by destroying the client that holds it.
    {
        auto client = getService()->makeClient("client");
        ASSERT_EQ(manager.issueForClient(client.get()), 0);
    }

    // Once the 1 hour default wait period has elapsed, the released lease is still not reused
    // because the configured wait period is 2 hours.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(3600)));
    auto client2 = getService()->makeClient("client2");
    ASSERT_EQ(manager.issueForClient(client2.get()), leaseSize);

    // One tick before the wait period elapses, the released lease must not be reused.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(3599)));
    auto client3 = getService()->makeClient("client3");
    ASSERT_EQ(manager.issueForClient(client3.get()), 2 * leaseSize);

    // Once the configured wait period has elapsed, the released lease is reused.
    tickSource->advance(duration_cast<Milliseconds>(Seconds(1)));
    auto client4 = getService()->makeClient("client4");
    ASSERT_EQ(manager.issueForClient(client4.get()), 0);
}

using OpIdPoolTestDeathTest = OpIdPoolTest;
DEATH_TEST_F(OpIdPoolTestDeathTest, ExhaustAvailableLeases, "invariant") {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());

    // Set a very large lease size so that we quickly run out of leases.
    const size_t maxNumClients = 8;
    const size_t leaseSize = (std::numeric_limits<OperationId>::max() / maxNumClients) + 1;
    manager.setLeaseSize_forTest(leaseSize);

    std::vector<ServiceContext::UniqueClient> clients;

    for (size_t i = 0; i <= maxNumClients; i++) {
        auto client = getService()->makeClient("test" + std::to_string(i));
        ASSERT_EQ(manager.issueForClient(client.get()), i * leaseSize);
        // Keep the client alive so that the lease is not released.
        clients.push_back(std::move(client));
    }

    // We have gone up to the maximum number of clients, and so this call will fail for a new
    // client.
    auto client = getService()->makeClient("test");
    manager.issueForClient(client.get());
}

/** ---------------------- _clientByOperationId map tests ---------------------
 * All tests below must have clients make an opCtx in order to successfully call findAndLockClient.
 */
TEST_F(OpIdPoolTest, OpIdMapIsCorrect) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());

    auto client = getService()->makeClient("test");
    auto opCtx = getServiceContext()->makeOperationContext(client.get());
    auto opId1 = client->getOperationContext()->getOpID();

    auto client2 = getService()->makeClient("test");
    auto opCtx2 = getServiceContext()->makeOperationContext(client2.get());
    auto opId2 = client2->getOperationContext()->getOpID();

    {
        auto clientFromMap1 = manager.findAndLockClient(opId1);
        ASSERT(clientFromMap1);
        ASSERT_EQ(client->getUUID(), clientFromMap1->getUUID());
    }
    {
        auto clientFromMap2 = manager.findAndLockClient(opId2);
        ASSERT(clientFromMap2);
        ASSERT_EQ(client2->getUUID(), clientFromMap2->getUUID());
    }
}

TEST_F(OpIdPoolTest, OpIdMapCorrectlyErasesClients) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());

    OperationId opId1;
    {
        auto client1 = getService()->makeClient("test");
        auto opCtx = getServiceContext()->makeOperationContext(client1.get());
        opId1 = client1->getOperationContext()->getOpID();
    }

    auto client2 = getService()->makeClient("test");
    auto opCtx2 = getServiceContext()->makeOperationContext(client2.get());
    auto opId2 = client2->getOperationContext()->getOpID();

    ASSERT_FALSE(manager.findAndLockClient(opId1));

    auto clientFromMap2 = manager.findAndLockClient(opId2);
    ASSERT(clientFromMap2);
    ASSERT_EQ(client2->getUUID(), clientFromMap2->getUUID());
}

TEST_F(OpIdPoolTest, OpIdMapHoldsCorrectValueForEveryId) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto client = getClient();

    // Iterate through every id and make sure that it is correctly mapped to client.
    for (size_t i = 0; i < defaultLeaseSize(); i++) {
        auto opCtx = getServiceContext()->makeOperationContext(client);
        ASSERT_EQ(opCtx->getOpID(), i);
        {
            auto clientFromMap = manager.findAndLockClient(i);
            ASSERT(clientFromMap);
            ASSERT_EQ(client->getUUID(), clientFromMap->getUUID());
        }
    }

    // Add another client with a new lease in, so that the first client's call to issueId after
    // renewing its lease will only succeed if it is truly issuing from the new lease (and not
    // succeeding because _usedIds + 1 = leaseSize).
    auto client2 = getService()->makeClient("test");
    auto opCtx2 = getServiceContext()->makeOperationContext(client2.get());
    ASSERT_EQ(client2->getOperationContext()->getOpID(), defaultLeaseSize());

    // This new lease's ids are correctly mapped to the client.
    auto opCtx = getServiceContext()->makeOperationContext(client);
    auto opIdFromNewLease = opCtx->getOpID();
    ASSERT_EQ(opIdFromNewLease, defaultLeaseSize() * 2);
    auto clientFromMap = manager.findAndLockClient(opIdFromNewLease);
    ASSERT(clientFromMap);
    ASSERT_EQ(client->getUUID(), clientFromMap->getUUID());
}

TEST_F(OpIdPoolTest, RenewLeaseErasesOldLeaseFromMap) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto client = getService()->makeClient("test");
    auto opCtx = getServiceContext()->makeOperationContext(client.get());
    auto opId1 = client->getOperationContext()->getOpID();

    // Force the client to renew its lease by exhausting the pool of ids.
    for (size_t i = 1; i < defaultLeaseSize() + 1; i++) {
        ASSERT_EQ(manager.issueForClient(client.get()), i);
    }

    // The outdated OperationId is now invalid in the map and does not map to the client.
    auto clientFromMap = manager.findAndLockClient(opId1);
    ASSERT_FALSE(clientFromMap);

    getServiceContext()->markOperationAsPendingDestruction(opCtx.get());
    opCtx.reset();

    // A newly issued OperationId correctly maps to the client.
    auto opCtx2 = getServiceContext()->makeOperationContext(client.get());
    auto opId2 = client->getOperationContext()->getOpID();
    auto clientFromMap2 = manager.findAndLockClient(opId2);
    ASSERT(clientFromMap2);
    ASSERT_EQ(client->getUUID(), clientFromMap2->getUUID());
}

TEST_F(OpIdPoolTest, ClientOpIdMustMatchOperationContextOpId) {
    OperationIdManager& manager = OperationIdManager::get(getServiceContext());
    auto client = getService()->makeClient("test");
    auto opCtx = getServiceContext()->makeOperationContext(client.get());
    auto opId1 = client->getOperationContext()->getOpID();

    // A newly issued OperationId that does not match the id of the opCtx on the client will not map
    // to the client.
    auto opId2 = manager.issueForClient(client.get());
    ASSERT_NOT_EQUALS(opId1, opId2);
    auto clientFromMap2 = manager.findAndLockClient(opId2);
    ASSERT_FALSE(clientFromMap2);
}

}  // namespace
}  // namespace mongo
