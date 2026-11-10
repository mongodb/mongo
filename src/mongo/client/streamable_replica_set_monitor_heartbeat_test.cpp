/**
 *    Copyright (C) 2026-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */


#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/client/mongo_uri.h"
#include "mongo/client/replica_set_monitor_stats.h"
#include "mongo/client/sdam/sdam_configuration.h"
#include "mongo/client/sdam/sdam_datatypes.h"
#include "mongo/client/sdam/topology_description.h"
#include "mongo/client/sdam/topology_listener.h"
#include "mongo/client/sdam/topology_manager.h"
#include "mongo/client/streamable_replica_set_monitor.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/executor/egress_connection_closer.h"
#include "mongo/executor/network_interface_mock.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/executor/thread_pool_task_executor_test_fixture.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/system_clock_source.h"

#include <memory>
#include <string>
#include <vector>

namespace mongo {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::IsEmpty;
using unittest::match::StatusIs;

class RecordingConnectionManager : public executor::EgressConnectionCloser {
public:
    void dropConnections(const Status&) override {
        ++dropAllCount;
    }
    void dropConnections(const HostAndPort& host, const Status& status) override {
        droppedHosts.push_back(host);
        lastStatus = status;
    }
    void setKeepOpen(const HostAndPort&, bool) override {}

    std::vector<HostAndPort> droppedHosts;
    int dropAllCount = 0;
    Status lastStatus = Status::OK();
};

class OnTopologyChangeEventTest : service_context_test::WithSetupTransportLayer,
                                  public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        auto network = std::make_unique<executor::NetworkInterfaceMock>();
        _net = network.get();
        _executor = executor::makeThreadPoolTestExecutor(std::move(network));
        _executor->startup();
    }

    void tearDown() override {
        _executor->shutdown();
        executor::NetworkInterfaceMock::InNetworkGuard(_net)->runReadyNetworkOperations();
        _executor->join();
        ServiceContextTest::tearDown();
    }

protected:
    std::shared_ptr<executor::ThreadPoolTaskExecutor> _executor;
    executor::NetworkInterfaceMock* _net{nullptr};
};

// Hiding a member removes it from the topology.
TEST_F(OnTopologyChangeEventTest, DropsConnectionsWhenHostLeavesTopology) {
    const HostAndPort host0{"localhost", 27017};
    const HostAndPort host1{"localhost", 27018};
    auto connectionManager = std::make_shared<RecordingConnectionManager>();
    const auto uri = uassertStatusOK(
        MongoURI::parse("mongodb://localhost:27017,localhost:27018/?replicaSet=testSet"));
    auto monitor = std::make_shared<StreamableReplicaSetMonitor>(
        uri,
        _executor,
        connectionManager,
        [] {},
        std::make_shared<ReplicaSetMonitorManagerStats>());

    sdam::SdamConfiguration sdamConfig(std::vector<HostAndPort>{host0},
                                       sdam::TopologyType::kReplicaSetNoPrimary,
                                       std::string("testSet"));
    monitor->initForTesting(
        std::make_unique<sdam::TopologyManagerImpl>(sdamConfig, SystemClockSource::get()));

    sdam::SdamConfiguration bothHosts(std::vector<HostAndPort>{host0, host1},
                                      sdam::TopologyType::kReplicaSetNoPrimary,
                                      std::string("testSet"));
    auto previous = sdam::TopologyDescription::create(bothHosts);
    auto unchanged = sdam::TopologyDescription::clone(*previous);
    static_cast<sdam::TopologyListener*>(monitor.get())
        ->onTopologyDescriptionChangedEvent(previous, unchanged);
    EXPECT_THAT(connectionManager->droppedHosts, IsEmpty());

    auto withoutHost1 = sdam::TopologyDescription::clone(*previous);
    withoutHost1->removeServerDescription(host1);
    static_cast<sdam::TopologyListener*>(monitor.get())
        ->onTopologyDescriptionChangedEvent(previous, withoutHost1);

    EXPECT_THAT(connectionManager->droppedHosts, ElementsAre(host1));
    EXPECT_THAT(connectionManager->lastStatus,
                StatusIs(Eq(ErrorCodes::PooledConnectionsDropped),
                         Eq("Host was removed from the replica set topology")));
    EXPECT_THAT(connectionManager->dropAllCount, Eq(0));

    monitor->drop();
}

}  // namespace
}  // namespace mongo
