// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/sharding_environment/sharding_initialization_mongod.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/client/remote_command_targeter_mock.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/ddl/sharding_util.h"
#include "mongo/db/global_catalog/index_on_config.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/sharding_catalog_client_impl.h"
#include "mongo/db/global_catalog/type_shard_identity.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_mock.h"
#include "mongo/db/repl/always_allow_non_local_writes.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/router_role/routing_cache/config_server_catalog_cache_loader_impl.h"
#include "mongo/db/router_role/routing_cache/shard_server_catalog_cache_loader_impl.h"
#include "mongo/db/s/migration_chunk_cloner_source_op_observer.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/sharding_environment/client/shard.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/shard_server_op_observer.h"
#include "mongo/db/sharding_environment/sharding_mongod_test_fixture.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/net/hostandport.h"

#include <algorithm>
#include <list>
#include <vector>

#include <boost/move/utility_core.hpp>

namespace mongo {
namespace {

/**
 * This test suite directly invokes the sharding initialization code and validates its behaviour and
 * proper state transitions.
 */
class ShardingInitializationMongoDTest : public ShardingMongoDTestFixture {
protected:
    boost::optional<ClusterRole> getClusterRoleOverride() const override {
        return ClusterRole{ClusterRole::ShardServer};
    }

    void setUp() override {
        ShardingMongoDTestFixture::setUp();

        ShardingInitializationMongoD::get(getServiceContext())
            ->setGlobalInitMethodForTest(
                [&](OperationContext* opCtx, const ShardIdentity& shardIdentity) {
                    const auto& configConnStr = shardIdentity.getConfigsvrConnectionString();

                    auto routerLoader = std::make_shared<ConfigServerCatalogCacheLoaderImpl>();
                    auto catalogCache = std::make_unique<CatalogCache>(opCtx->getServiceContext(),
                                                                       std::move(routerLoader));

                    auto shardLoader = std::make_shared<ShardServerCatalogCacheLoaderImpl>(
                        std::make_unique<ConfigServerCatalogCacheLoaderImpl>());
                    uassertStatusOK(initializeGlobalShardingStateForMongodForTest(
                        configConnStr, std::move(catalogCache), std::move(shardLoader)));

                    // Set the ConnectionString return value on the mock targeter so that later
                    // calls to the targeter's getConnString() return the appropriate value
                    auto configTargeter = RemoteCommandTargeterMock::get(
                        shardRegistry()->getConfigShard()->getTargeter());
                    configTargeter->setConnectionStringReturnValue(configConnStr);
                    configTargeter->setFindHostReturnValue(configConnStr.getServers()[0]);
                });

        _dbDirectClient = std::make_unique<DBDirectClient>(operationContext());
    }

    void tearDown() override {
        _dbDirectClient.reset();

        // Restore the defaults before calling tearDown
        storageGlobalParams.queryableBackupMode = false;
        serverGlobalParams.overrideShardIdentity = BSONObj();

        ShardingMongoDTestFixture::tearDown();
    }

    std::unique_ptr<ShardingCatalogClient> makeShardingCatalogClient() override {
        return std::make_unique<ShardingCatalogClientImpl>(/*overrideConfigShard=*/nullptr);
    }

    auto* shardingInitialization() {
        return ShardingInitializationMongoD::get(getServiceContext());
    }

    auto* shardingState() {
        return ShardingState::get(getServiceContext());
    }

    const std::string kShardName{"TestShard"};
    const ShardIdentity kShardIdentityDoc{
        kShardName, OID::gen(), ConnectionString::forReplicaSet(kShardName, {HostAndPort("a:1")})};

    // Used to write to set up local collections before exercising server logic.
    std::unique_ptr<DBDirectClient> _dbDirectClient;
};

/**
 * This class emulates the server being started as a standalone node for the scope for which it is
 * used
 */
class ScopedSetStandaloneMode {
public:
    explicit ScopedSetStandaloneMode(ServiceContext* serviceContext)
        : _serviceContext(serviceContext) {
        serverGlobalParams.clusterRole = ClusterRole::None;
        _serviceContext->resetOpObserver_forTest(std::make_unique<OpObserverRegistry>());
    }

    ~ScopedSetStandaloneMode() {
        serverGlobalParams.clusterRole = ClusterRole::ShardServer;
        _serviceContext->resetOpObserver_forTest([&] {
            auto opObserver = std::make_unique<OpObserverRegistry>();
            opObserver->addObserver(
                std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerMock>()));
            opObserver->addObserver(std::make_unique<MigrationChunkClonerSourceOpObserver>());
            opObserver->addObserver(std::make_unique<ShardServerOpObserver>());
            return opObserver;
        }());
    }

private:
    ServiceContext* const _serviceContext;
};

TEST_F(ShardingInitializationMongoDTest, ValidShardIdentitySucceeds) {
    // Must hold a lock to call initializeFromShardIdentity.
    Lock::GlobalWrite lk(operationContext());

    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(OID::gen());

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);
    shardingState()->assertCanAcceptShardedCommands();
    ASSERT(shardingState()->enabled());
    ASSERT_EQ(kShardName, shardingState()->shardId());
    ASSERT_EQ("config/a:1,b:2", shardRegistry()->getConfigServerConnectionString().toString());
}

TEST_F(ShardingInitializationMongoDTest, InitWhilePreviouslyInErrorStateWillStayInErrorState) {
    // Must hold a lock to call initializeFromShardIdentity.
    Lock::GlobalWrite lk(operationContext());

    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(OID::gen());

    shardingInitialization()->setGlobalInitMethodForTest(
        [](OperationContext* opCtx, const ShardIdentity& shardIdentity) {
            uasserted(ErrorCodes::ShutdownInProgress, "Not an actual shutdown");
        });

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);

    // ShardingState is now in error state, attempting to call it again will still result in error.
    shardingInitialization()->setGlobalInitMethodForTest(
        [](OperationContext* opCtx, const ShardIdentity& shardIdentity) {
            FAIL("Should not be invoked!");
        });

    ASSERT_THROWS_CODE(
        shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity),
        AssertionException,
        ErrorCodes::ManualInterventionRequired);
    ASSERT_THROWS_CODE(shardingState()->assertCanAcceptShardedCommands(),
                       AssertionException,
                       ErrorCodes::ManualInterventionRequired);
    ASSERT_THROWS_CODE(
        shardingState()->enabled(), AssertionException, ErrorCodes::ManualInterventionRequired);
}

TEST_F(ShardingInitializationMongoDTest, InitializeAgainWithMatchingShardIdentitySucceeds) {
    // Must hold a lock to call initializeFromShardIdentity.
    Lock::GlobalWrite lk(operationContext());

    auto clusterID = OID::gen();
    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(clusterID);

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);

    ShardIdentityType shardIdentity2;
    shardIdentity2.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity2.setShardName(kShardName);
    shardIdentity2.setClusterId(clusterID);

    shardingInitialization()->setGlobalInitMethodForTest(
        [](OperationContext* opCtx, const ShardIdentity& shardIdentity) {
            FAIL("Should not be invoked!");
        });

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity2);

    shardingState()->assertCanAcceptShardedCommands();
    ASSERT_TRUE(shardingState()->enabled());

    ASSERT_EQ(kShardName, shardingState()->shardId());
    ASSERT_EQ("config/a:1,b:2", shardRegistry()->getConfigServerConnectionString().toString());
}

TEST_F(ShardingInitializationMongoDTest, InitializeAgainWithNonMatchingShardIdentityFails) {
    // Must hold a lock to call initializeFromShardIdentity.
    Lock::GlobalWrite lk(operationContext());

    auto clusterID = OID::gen();
    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(clusterID);

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);

    shardingInitialization()->setGlobalInitMethodForTest(
        [](OperationContext* opCtx, const ShardIdentity& shardIdentity) {
            FAIL("Should not be invoked!");
        });

    // Running again the initialization with a different shardName must result in an error
    {
        ShardIdentityType shardIdentity2 = shardIdentity;
        shardIdentity2.setShardName("AnotherShardName");
        ASSERT_THROWS_CODE(shardingInitialization()->initializeFromShardIdentity(operationContext(),
                                                                                 shardIdentity2),
                           AssertionException,
                           40371);
    }

    // Running again the initialization with a different clusterId must result in an error
    {
        ShardIdentityType shardIdentity2 = shardIdentity;
        shardIdentity2.setClusterId(OID::gen());
        ASSERT_THROWS_CODE(shardingInitialization()->initializeFromShardIdentity(operationContext(),
                                                                                 shardIdentity2),
                           AssertionException,
                           40372);
    }

    // Running again the initialization with a different ReplicaSetName must result in an error
    {
        ShardIdentityType shardIdentity2 = shardIdentity;
        shardIdentity2.setConfigsvrConnectionString(
            ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config2"));
        ASSERT_THROWS_CODE(shardingInitialization()->initializeFromShardIdentity(operationContext(),
                                                                                 shardIdentity2),
                           AssertionException,
                           40374);
    }
}

TEST_F(ShardingInitializationMongoDTest, InitializeAgainWithMatchingReplSetNameSucceeds) {
    // Must hold a lock to call initializeFromShardIdentity.
    Lock::GlobalWrite lk(operationContext());

    auto clusterID = OID::gen();
    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(clusterID);

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);

    ShardIdentityType shardIdentity2;
    shardIdentity2.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "b:2,c:3", "config"));
    shardIdentity2.setShardName(kShardName);
    shardIdentity2.setClusterId(clusterID);

    shardingInitialization()->setGlobalInitMethodForTest(
        [](OperationContext* opCtx, const ShardIdentity& shardIdentity) {
            FAIL("Should not be invoked!");
        });

    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity2);

    shardingState()->assertCanAcceptShardedCommands();
    ASSERT_TRUE(shardingState()->enabled());

    ASSERT_EQ(kShardName, shardingState()->shardId());
    ASSERT_EQ("config/a:1,b:2", shardRegistry()->getConfigServerConnectionString().toString());
}

// The tests below check for different combinations of the compatible startup parameters for
// --shardsvr, --overrideShardIdentity, and queryableBackup mode

/**
 * queryableBackupMode and --shardsvr
 */
TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededQueryableBackupModeAndShardServerAndNoOverrideShardIdentity) {
    storageGlobalParams.queryableBackupMode = true;

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededQueryableBackupModeAndShardServerAndInvalidOverrideShardIdentity) {
    storageGlobalParams.queryableBackupMode = true;
    serverGlobalParams.overrideShardIdentity =
        BSON("_id" << "shardIdentity" << ShardIdentity::kShardNameFieldName << kShardName
                   << ShardIdentity::kClusterIdFieldName << OID::gen()
                   << ShardIdentity::kConfigsvrConnectionStringFieldName << "invalid");

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::UnsupportedFormat);
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededQueryableBackupModeAndShardServerAndValidOverrideShardIdentity) {
    storageGlobalParams.queryableBackupMode = true;
    serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    serverGlobalParams.overrideShardIdentity = [&] {
        ShardIdentityType shardIdentity;
        shardIdentity.setConfigsvrConnectionString(
            ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
        shardIdentity.setShardName(kShardName);
        shardIdentity.setClusterId(OID::gen());
        ASSERT_OK(shardIdentity.validate());
        return shardIdentity.toShardIdentityDocument();
    }();

    Lock::GlobalWrite lk(operationContext());
    shardingInitialization()->initializeFromShardIdentity(operationContext(), kShardIdentityDoc);
    ASSERT(shardingState()->enabled());

    // A second call with the same parameters shouldn't trigger any error.
    shardingInitialization()->initializeFromShardIdentity(operationContext(), kShardIdentityDoc);
    ASSERT(shardingState()->enabled());
}

/**
 * queryableBackupMode and not --shardsvr
 */
TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededQueryableBackupModeAndNotShardServerAndNoOverrideShardIdentity) {
    storageGlobalParams.queryableBackupMode = true;
    serverGlobalParams.clusterRole = ClusterRole::None;

    ASSERT(!ShardingInitializationMongoD::getShardIdentityDoc(operationContext()));
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededQueryableBackupModeAndNotShardServerAndInvalidOverrideShardIdentity) {
    storageGlobalParams.queryableBackupMode = true;
    serverGlobalParams.clusterRole = ClusterRole::None;
    serverGlobalParams.overrideShardIdentity = BSON("_id" << "shardIdentity"
                                                          << "configsvrConnectionString"
                                                          << "invalid");

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededQueryableBackupModeAndNotShardServerAndValidOverrideShardIdentity) {
    storageGlobalParams.queryableBackupMode = true;
    serverGlobalParams.clusterRole = ClusterRole::None;
    serverGlobalParams.overrideShardIdentity = [&] {
        ShardIdentityType shardIdentity;
        shardIdentity.setConfigsvrConnectionString(
            ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
        shardIdentity.setShardName(kShardName);
        shardIdentity.setClusterId(OID::gen());
        ASSERT_OK(shardIdentity.validate());
        return shardIdentity.toShardIdentityDocument();
    }();

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

/**
 * not queryableBackupMode and --overrideShardIdentity
 */
TEST_F(ShardingInitializationMongoDTest,
       InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndInvalidOverrideShardIdentity) {
    serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    serverGlobalParams.overrideShardIdentity = BSON("_id" << "shardIdentity"
                                                          << "configsvrConnectionString"
                                                          << "invalid");

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);

    // Should error regardless of cluster role
    serverGlobalParams.clusterRole = ClusterRole::None;
    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(ShardingInitializationMongoDTest,
       InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndValidOverrideShardIdentity) {
    serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    serverGlobalParams.overrideShardIdentity = [&] {
        ShardIdentityType shardIdentity;
        shardIdentity.setConfigsvrConnectionString(
            ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
        shardIdentity.setShardName(kShardName);
        shardIdentity.setClusterId(OID::gen());
        ASSERT_OK(shardIdentity.validate());
        return shardIdentity.toShardIdentityDocument();
    }();

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);

    // Should error regardless of cluster role
    serverGlobalParams.clusterRole = ClusterRole::None;
    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

/**
 * not queryableBackupMode and --shardsvr
 */
TEST_F(ShardingInitializationMongoDTest,
       InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndShardServerAndNoShardIdentity) {
    ASSERT(!ShardingInitializationMongoD::getShardIdentityDoc(operationContext()));
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndShardServerAndInvalidShardIdentity) {
    // Insert the shardIdentity doc to disk while pretending that we are in "standalone" mode,
    // otherwise OpObserver for inserts will prevent the insert from occurring because the
    // shardIdentity doc is invalid
    {
        ScopedSetStandaloneMode standalone(getServiceContext());

        BSONObj invalidShardIdentity =
            BSON("_id" << "shardIdentity" << ShardIdentity::kShardNameFieldName << kShardName
                       << ShardIdentity::kClusterIdFieldName << OID::gen()
                       << ShardIdentity::kConfigsvrConnectionStringFieldName << "invalid");

        _dbDirectClient->insert(NamespaceString::kServerConfigurationNamespace,
                                invalidShardIdentity);
    }

    ASSERT_THROWS_CODE(ShardingInitializationMongoD::getShardIdentityDoc(operationContext()),
                       AssertionException,
                       ErrorCodes::UnsupportedFormat);
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndShardServerAndValidShardIdentity) {
    // Insert the shardIdentity doc to disk while pretending that we are in "standalone" mode,
    // otherwise OpObserver for inserts will prevent the insert from occurring because the
    // shardIdentity doc is invalid
    {
        ScopedSetStandaloneMode standalone(getServiceContext());

        BSONObj validShardIdentity = [&] {
            ShardIdentityType shardIdentity;
            shardIdentity.setConfigsvrConnectionString(ConnectionString(
                ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
            shardIdentity.setShardName(kShardName);
            shardIdentity.setClusterId(OID::gen());
            ASSERT_OK(shardIdentity.validate());
            return shardIdentity.toShardIdentityDocument();
        }();

        _dbDirectClient->insert(NamespaceString::kServerConfigurationNamespace, validShardIdentity);
    }

    Lock::GlobalWrite lk(operationContext());
    shardingInitialization()->initializeFromShardIdentity(operationContext(), kShardIdentityDoc);
    ASSERT(shardingState()->enabled());

    // A second call with the same parameters shouldn't trigger any error.
    shardingInitialization()->initializeFromShardIdentity(operationContext(), kShardIdentityDoc);
    ASSERT(shardingState()->enabled());
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndShardServerAsIfLogicalInitialSync) {
    // No valid ShardIdentity yet, since we will get it through initial sync.

    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(OID::gen());
    ASSERT_OK(shardIdentity.validate());

    // An OpObserver will react to this insertion and initialize the ShardingState.
    _dbDirectClient->insert(NamespaceString::kServerConfigurationNamespace,
                            shardIdentity.toShardIdentityDocument());
    ASSERT(shardingState()->enabled());

    // This call represents the one done by the onConsistentDataAvailable. It should be a no-op.
    Lock::GlobalWrite lk(operationContext());
    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);
    ASSERT(shardingState()->enabled());
}

TEST_F(ShardingInitializationMongoDTest,
       InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndShardServerAsIfFCBIS) {
    ShardIdentityType shardIdentity;
    shardIdentity.setConfigsvrConnectionString(
        ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
    shardIdentity.setShardName(kShardName);
    shardIdentity.setClusterId(OID::gen());
    ASSERT_OK(shardIdentity.validate());

    // Insert the shardIdentity doc to disk while pretending that we are in "standalone" mode,
    // otherwise OpObserver for inserts will prevent the insert from occurring because the
    // shardIdentity doc is invalid
    {
        ScopedSetStandaloneMode standalone(getServiceContext());
        _dbDirectClient->insert(NamespaceString::kServerConfigurationNamespace,
                                shardIdentity.toShardIdentityDocument());
    }

    ASSERT(!shardingState()->enabled());

    // This call represents the one done by the onConsistentDataAvailable. It should be a no-op.
    Lock::GlobalWrite lk(operationContext());
    shardingInitialization()->initializeFromShardIdentity(operationContext(), shardIdentity);
}

/**
 * not queryableBackupMode and not --shardsvr
 */
TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndNotShardServerAndNoShardIdentity) {
    ScopedSetStandaloneMode standalone(getServiceContext());

    ASSERT(!ShardingInitializationMongoD::getShardIdentityDoc(operationContext()));
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndNotShardServerAndInvalidShardIdentity) {
    ScopedSetStandaloneMode standalone(getServiceContext());

    _dbDirectClient->insert(NamespaceString::kServerConfigurationNamespace,
                            BSON("_id" << "shardIdentity"
                                       << "configsvrConnectionString"
                                       << "invalid"));

    // The shardIdentity doc on disk, even if invalid, is ignored if the ClusterRole is None. This
    // is to allow fixing the shardIdentity doc by starting without --shardsvr.
    ASSERT(!ShardingInitializationMongoD::getShardIdentityDoc(operationContext()));
}

TEST_F(
    ShardingInitializationMongoDTest,
    InitializeShardingAwarenessIfNeededNotQueryableBackupModeAndNotShardServerAndValidShardIdentity) {
    ScopedSetStandaloneMode standalone(getServiceContext());

    BSONObj validShardIdentity = [&] {
        ShardIdentityType shardIdentity;
        shardIdentity.setConfigsvrConnectionString(
            ConnectionString(ConnectionString::ConnectionType::kReplicaSet, "a:1,b:2", "config"));
        shardIdentity.setShardName(kShardName);
        shardIdentity.setClusterId(OID::gen());
        ASSERT_OK(shardIdentity.validate());
        return shardIdentity.toShardIdentityDocument();
    }();

    _dbDirectClient->insert(NamespaceString::kServerConfigurationNamespace, validShardIdentity);

    // The shardIdentity doc on disk, even if invalid, is ignored if the ClusterRole is None. This
    // is to allow fixing the shardIdentity doc by starting without --shardsvr.
    ASSERT(!ShardingInitializationMongoD::getShardIdentityDoc(operationContext()));
}

using ShardServerIndexTest = ShardingMongoDTestFixture;

/**
 * Helper to get the list of indexes on a namespace using DBDirectClient.
 */
std::list<BSONObj> getIndexes(OperationContext* opCtx, const NamespaceString& nss) {
    DBDirectClient client(opCtx);
    const bool includeBuildUUIDs = false;
    const int options = 0;
    return client.getIndexSpecs(nss, includeBuildUUIDs, options);
}

Status ensureShardServerIndexesAtStepUp(OperationContext* opCtx) {
    auto* replCoord =
        static_cast<repl::ReplicationCoordinatorMock*>(repl::ReplicationCoordinator::get(opCtx));
    const auto canAcceptNonLocalWrites = replCoord->canAcceptNonLocalWrites();
    replCoord->setCanAcceptNonLocalWrites(false);

    Status status = Status::OK();
    {
        repl::AllowNonLocalWritesBlock allowNonLocalWrites(opCtx);
        status = ensureShardServerIndexes(opCtx);
    }

    replCoord->setCanAcceptNonLocalWrites(canAcceptNonLocalWrites);
    return status;
}

TEST_F(ShardServerIndexTest, CreatesCollectionsAndIndexes) {
    ASSERT_OK(ensureShardServerIndexesAtStepUp(operationContext()));

    // config.rangeDeletions should have _id + the range deletion index.
    auto rangeDeletionIndexes =
        getIndexes(operationContext(), NamespaceString::kRangeDeletionNamespace);
    ASSERT_EQ(2U, rangeDeletionIndexes.size());

    // config.shard.catalog.collections should have _id + the chunk reaper index.
    auto collectionsIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogCollectionsNamespace);
    ASSERT_EQ(2U, collectionsIndexes.size());

    // config.shard.catalog.chunks should have _id + 4 custom indexes + the chunk reaper index.
    auto chunksIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogChunksNamespace);
    ASSERT_EQ(6U, chunksIndexes.size());
}

TEST_F(ShardServerIndexTest, IdempotentWhenCalledMultipleTimes) {
    // First call.
    ASSERT_OK(ensureShardServerIndexesAtStepUp(operationContext()));

    // Second call should also succeed without errors.
    ASSERT_OK(ensureShardServerIndexesAtStepUp(operationContext()));

    // Verify index counts remain the same.
    auto rangeDeletionIndexes =
        getIndexes(operationContext(), NamespaceString::kRangeDeletionNamespace);
    ASSERT_EQ(2U, rangeDeletionIndexes.size());

    auto collectionsIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogCollectionsNamespace);
    ASSERT_EQ(2U, collectionsIndexes.size());

    auto chunksIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogChunksNamespace);
    ASSERT_EQ(6U, chunksIndexes.size());
}

bool hasIndexWithKey(const std::list<BSONObj>& indexes, const BSONObj& key) {
    return std::any_of(indexes.begin(), indexes.end(), [&](const BSONObj& index) {
        return index["key"].Obj().woCompare(key) == 0;
    });
}

TEST_F(ShardServerIndexTest, DoesNotCreateChunkReaperIndexesWhenChunkReaperIsDisabled) {
    unittest::ServerParameterGuard featureFlag{"featureFlagChunkReaper", false};
    ASSERT_OK(ensureShardServerIndexesAtStepUp(operationContext()));

    ASSERT_EQ(
        1U,
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogCollectionsNamespace)
            .size());
    ASSERT_EQ(
        5U,
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogChunksNamespace).size());
}

TEST_F(ShardServerIndexTest, CreatesChunkReaperIndexesWhenChunkReaperIsEnabled) {
    unittest::ServerParameterGuard featureFlag{"featureFlagChunkReaper", true};
    ASSERT_OK(ensureShardServerIndexesAtStepUp(operationContext()));

    // config.shard.catalog.collections should have _id + the chunk reaper index.
    const auto collectionsIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogCollectionsNamespace);
    ASSERT_EQ(2U, collectionsIndexes.size());
    for (const auto& spec : getChunkReaperShardCatalogCollectionsIndexSpecs()) {
        ASSERT_TRUE(hasIndexWithKey(collectionsIndexes, spec.keys)) << spec.keys;
    }

    // config.shard.catalog.chunks should have _id + 4 custom indexes + the chunk reaper index.
    const auto chunksIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogChunksNamespace);
    ASSERT_EQ(6U, chunksIndexes.size());
    for (const auto& spec : getChunkReaperShardCatalogChunksIndexSpecs()) {
        ASSERT_TRUE(hasIndexWithKey(chunksIndexes, spec.keys)) << spec.keys;
    }
}

using ShardServerIndexDeathTest = ShardServerIndexTest;

DEATH_TEST_F(ShardServerIndexDeathTest,
             ContinuesCreatingIndexesAfterNonEmptyCollectionError,
             "12352501") {
    // Make the range deletions collection non-empty without its required non-unique index.
    DBDirectClient client(operationContext());
    client.insert(NamespaceString::kRangeDeletionNamespace, BSON("_id" << 1));

    auto status = ensureShardServerIndexesAtStepUp(operationContext());
    ASSERT_EQ(12352501, status.code());

    // The shard catalog collections and chunks indexes are still created before the function
    // returns the range deletions collection failure.
    auto rangeDeletionIndexes =
        getIndexes(operationContext(), NamespaceString::kRangeDeletionNamespace);
    ASSERT_EQ(1U, rangeDeletionIndexes.size());

    auto collectionsIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogCollectionsNamespace);
    ASSERT_EQ(2U, collectionsIndexes.size());

    auto chunksIndexes =
        getIndexes(operationContext(), NamespaceString::kConfigShardCatalogChunksNamespace);
    ASSERT_EQ(6U, chunksIndexes.size());
}

}  // namespace
}  // namespace mongo
