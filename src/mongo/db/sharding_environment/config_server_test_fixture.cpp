// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/sharding_environment/config_server_test_fixture.h"

#include "mongo/base/checked_cast.h"
#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bson_field.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/client/connection_string.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/sharding_catalog_client_impl.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/global_catalog/type_collection_gen.h"
#include "mongo/db/global_catalog/type_database_gen.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/query/write_ops/write_ops_parsers.h"
#include "mongo/db/repl/always_allow_non_local_writes.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/router_role/routing_cache/config_server_catalog_cache_loader_impl.h"
#include "mongo/db/router_role/routing_cache/routing_information_cache.h"
#include "mongo/db/router_role/routing_cache/shard_server_catalog_cache_loader_impl.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/sharding_environment/client/config_shard_wrapper.h"
#include "mongo/db/sharding_environment/config_server_op_observer.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/executor/network_connection_hook.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/executor/task_executor_test_fixture.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/executor/thread_pool_task_executor_test_fixture.h"
#include "mongo/s/balancer_configuration.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/s/write_ops/batched_command_response.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <memory>
#include <typeinfo>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>

namespace mongo {

using executor::NetworkInterfaceMock;
using executor::NetworkTestEnv;

using std::string;
using std::vector;

namespace {
ReadPreferenceSetting kReadPref(ReadPreference::PrimaryOnly);
}  // namespace

ConfigServerTestFixture::ConfigServerTestFixture(Options options, bool setUpMajorityReads)
    : ShardingMongoDTestFixture(std::move(options), setUpMajorityReads) {}

ConfigServerTestFixture::~ConfigServerTestFixture() = default;

void ConfigServerTestFixture::setUpAndInitializeConfigDb() {
    ConfigServerTestFixture::setUp();
    // Initialize the config database while we have exclusive access.
    ASSERT_OK(initializeConfigDatabaseIfNeededAtStepUp());
}

Status ConfigServerTestFixture::initializeConfigDatabaseIfNeededAtStepUp() {
    auto* opCtx = operationContext();
    const auto canAcceptNonLocalWrites = replicationCoordinator()->canAcceptNonLocalWrites();
    replicationCoordinator()->setCanAcceptNonLocalWrites(false);

    Status status = Status::OK();
    {
        repl::AllowNonLocalWritesBlock allowNonLocalWrites(opCtx);
        status = ShardingCatalogManager::get(opCtx)->initializeConfigDatabaseIfNeeded(opCtx);
    }

    replicationCoordinator()->setCanAcceptNonLocalWrites(canAcceptNonLocalWrites);
    return status;
}

void ConfigServerTestFixture::setUp() {
    ShardingMongoDTestFixture::setUp();

    // TODO: SERVER-26919 set the flag on the mock repl coordinator just for the window where it
    // actually needs to bypass the op observer.
    replicationCoordinator()->alwaysAllowWrites(true);

    // Initialize sharding components as a config server.
    serverGlobalParams.clusterRole = {ClusterRole::ShardServer, ClusterRole::ConfigServer};

    // The catalog manager requires a special executor used for operations during addShard.
    auto specialNet(std::make_unique<executor::NetworkInterfaceMock>());
    _mockNetworkForAddShard = specialNet.get();

    auto specialExec(makeThreadPoolTestExecutor(std::move(specialNet)));
    _executorForAddShard = specialExec.get();

    _addShardNetworkTestEnv =
        std::make_unique<NetworkTestEnv>(_executorForAddShard, _mockNetworkForAddShard);

    // And a gossiping executor for addShard commands issued after the shard identity is installed.
    auto gossipNet(std::make_unique<executor::NetworkInterfaceMock>());
    _mockNetworkForAddShardGossip = gossipNet.get();

    auto gossipExec(makeThreadPoolTestExecutor(std::move(gossipNet)));
    _executorForAddShardGossip = gossipExec.get();

    _addShardGossipNetworkTestEnv =
        std::make_unique<NetworkTestEnv>(_executorForAddShardGossip, _mockNetworkForAddShardGossip);

    auto routerLoader = std::make_shared<ConfigServerCatalogCacheLoaderImpl>();
    auto catalogCache =
        std::make_unique<CatalogCache>(getServiceContext(), std::move(routerLoader));

    auto shardLoader = std::make_shared<ShardServerCatalogCacheLoaderImpl>(
        std::make_unique<ConfigServerCatalogCacheLoaderImpl>());
    uassertStatusOK(initializeGlobalShardingStateForMongodForTest(
        ConnectionString::forLocal(), std::move(catalogCache), std::move(shardLoader)));

    RoutingInformationCache::setOverride(getServiceContext(),
                                         Grid::get(getServiceContext())->catalogCache());

    auto shardLocal = Grid::get(getServiceContext())->shardRegistry()->createLocalConfigShard();
    ASSERT_EQ(typeid(*shardLocal).name(), typeid(ConfigShardWrapper).name());
    auto localCatalogClient = std::make_unique<ShardingCatalogClientImpl>(shardLocal);
    ShardingCatalogManager::create(getServiceContext(),
                                   std::move(specialExec),
                                   std::move(gossipExec),
                                   std::move(shardLocal),
                                   std::move(localCatalogClient));

    ReadWriteConcernDefaults::create(getService(), _lookupMock.getFetchDefaultsFn());
}

void ConfigServerTestFixture::tearDown() {
    _addShardNetworkTestEnv = nullptr;
    _executorForAddShard = nullptr;
    _mockNetworkForAddShard = nullptr;
    _addShardGossipNetworkTestEnv = nullptr;
    _executorForAddShardGossip = nullptr;
    _mockNetworkForAddShardGossip = nullptr;

    ShardingCatalogManager::clearForTests(getServiceContext());

    ShardingMongoDTestFixture::tearDown();
}

std::unique_ptr<ShardingCatalogClient> ConfigServerTestFixture::makeShardingCatalogClient() {
    return std::make_unique<ShardingCatalogClientImpl>(/*overrideConfigShard=*/nullptr);
}

std::unique_ptr<BalancerConfiguration> ConfigServerTestFixture::makeBalancerConfiguration() {
    return std::make_unique<BalancerConfiguration>();
}

std::unique_ptr<ClusterCursorManager> ConfigServerTestFixture::makeClusterCursorManager() {
    return std::make_unique<ClusterCursorManager>(getServiceContext()->getPreciseClockSource());
}

executor::NetworkInterfaceMock* ConfigServerTestFixture::networkForAddShard() const {
    invariant(_mockNetworkForAddShard);
    return _mockNetworkForAddShard;
}

executor::NetworkInterfaceMock* ConfigServerTestFixture::networkForAddShardGossip() const {
    invariant(_mockNetworkForAddShardGossip);
    return _mockNetworkForAddShardGossip;
}

executor::TaskExecutor* ConfigServerTestFixture::executorForAddShard() const {
    invariant(_executorForAddShard);
    return _executorForAddShard;
}

void ConfigServerTestFixture::onCommandForAddShard(NetworkTestEnv::OnCommandFunction func) {
    _addShardNetworkTestEnv->onCommand(func);
}

void ConfigServerTestFixture::onCommandForAddShardGossip(NetworkTestEnv::OnCommandFunction func) {
    _addShardGossipNetworkTestEnv->onCommand(func);
}

std::shared_ptr<Shard> ConfigServerTestFixture::getConfigShard() const {
    return shardRegistry()->getConfigShard();
}

Status ConfigServerTestFixture::insertToConfigCollection(OperationContext* opCtx,
                                                         const NamespaceString& ns,
                                                         const BSONObj& doc) {
    auto insertResponse = getConfigShard()->runCommandWithIndefiniteRetries(
        opCtx,
        kReadPref,
        ns.dbName(),
        [&]() {
            write_ops::InsertCommandRequest insertOp(ns);
            insertOp.setDocuments({doc});
            return insertOp.toBSON();
        }(),
        Milliseconds(defaultConfigCommandTimeoutMS.load()),
        Shard::RetryPolicy::kNoRetry);

    BatchedCommandResponse batchResponse;
    auto status = Shard::CommandResponse::processBatchWriteResponse(insertResponse, &batchResponse);
    return status;
}

Status ConfigServerTestFixture::updateToConfigCollection(OperationContext* opCtx,
                                                         const NamespaceString& ns,
                                                         const BSONObj& query,
                                                         const BSONObj& update,
                                                         const bool upsert) {
    auto updateResponse = getConfigShard()->runCommandWithIndefiniteRetries(
        opCtx,
        kReadPref,
        ns.dbName(),
        [&]() {
            write_ops::UpdateCommandRequest updateOp(ns);
            updateOp.setUpdates({[&] {
                write_ops::UpdateOpEntry entry;
                entry.setQ(query);
                entry.setU(write_ops::UpdateModification::parseFromClassicUpdate(update));
                entry.setUpsert(upsert);
                return entry;
            }()});
            return updateOp.toBSON();
        }(),
        Milliseconds(defaultConfigCommandTimeoutMS.load()),
        Shard::RetryPolicy::kNoRetry);


    BatchedCommandResponse batchResponse;
    auto status = Shard::CommandResponse::processBatchWriteResponse(updateResponse, &batchResponse);
    return status;
}

Status ConfigServerTestFixture::deleteToConfigCollection(OperationContext* opCtx,
                                                         const NamespaceString& ns,
                                                         const BSONObj& doc,
                                                         const bool multi) {
    auto deleteResponse = getConfigShard()->runCommandWithIndefiniteRetries(
        opCtx,
        kReadPref,
        ns.dbName(),
        [&]() {
            write_ops::DeleteCommandRequest deleteOp(ns);
            deleteOp.setDeletes({[&] {
                write_ops::DeleteOpEntry entry;
                entry.setQ(doc);
                entry.setMulti(multi);
                return entry;
            }()});
            return deleteOp.toBSON();
        }(),
        Milliseconds(defaultConfigCommandTimeoutMS.load()),
        Shard::RetryPolicy::kNoRetry);


    BatchedCommandResponse batchResponse;
    auto status = Shard::CommandResponse::processBatchWriteResponse(deleteResponse, &batchResponse);
    return status;
}

StatusWith<BSONObj> ConfigServerTestFixture::findOneOnConfigCollection(OperationContext* opCtx,
                                                                       const NamespaceString& ns,
                                                                       const BSONObj& filter,
                                                                       const BSONObj& sort) {
    auto config = getConfigShard();
    invariant(config);

    auto findStatus = config->exhaustiveFindOnConfig(
        opCtx, kReadPref, repl::ReadConcernArgs::kMajority, ns, filter, sort, 1);
    if (!findStatus.isOK()) {
        return findStatus.getStatus();
    }

    auto findResult = findStatus.getValue();
    if (findResult.docs.empty()) {
        return Status(ErrorCodes::NoMatchingDocument, "No document found");
    }

    invariant(findResult.docs.size() == 1);
    return findResult.docs.front().getOwned();
}

void ConfigServerTestFixture::setupShards(const std::vector<ShardType>& shards) {
    const auto decorateWithUuid = [](const ShardType& shard) {
        if (shard.getUuid()) {
            return shard;
        }

        auto decoratedShard = shard;
        if (shard.getName() == ShardId::kConfigServerId) {
            decoratedShard.setUuid(ShardType::kConfigServerUuid);
        } else {
            decoratedShard.setUuid(UUID::gen());
        }
        return decoratedShard;
    };

    const NamespaceString shardNS(NamespaceString::kConfigsvrShardsNamespace);
    for (auto& shard : shards) {
        ASSERT_OK(insertToConfigCollection(
            operationContext(), shardNS, decorateWithUuid(shard).toBSON()));
    }
}

StatusWith<ShardType> ConfigServerTestFixture::getShardDoc(OperationContext* opCtx,
                                                           const std::string& shardId) {
    auto doc = findOneOnConfigCollection(
        opCtx, NamespaceString::kConfigsvrShardsNamespace, BSON(ShardType::name(shardId)));
    if (!doc.isOK()) {
        if (doc.getStatus() == ErrorCodes::NoMatchingDocument) {
            return {ErrorCodes::ShardNotFound,
                    str::stream() << "shard " << shardId << " does not exist"};
        }
        return doc.getStatus();
    }

    return ShardType::fromBSON(doc.getValue());
}

CollectionType ConfigServerTestFixture::setupCollection(
    const NamespaceString& nss,
    const KeyPattern& shardKey,
    const std::vector<ChunkType>& chunks,
    std::function<void(CollectionType& coll)> collectionCustomizer) {
    auto dbDoc =
        findOneOnConfigCollection(operationContext(),
                                  NamespaceString::kConfigDatabasesNamespace,
                                  BSON(DatabaseType::kDbNameFieldName << nss.db_forTest()));
    if (!dbDoc.isOK()) {
        // If the database is not setup, choose the first available shard as primary to implicitly
        // create the db
        auto swShardDoc = findOneOnConfigCollection(
            operationContext(), NamespaceString::kConfigsvrShardsNamespace, BSONObj());
        invariant(swShardDoc, "At least one shard should be setup when initializing a collection");
        auto shard = uassertStatusOK(ShardType::fromBSON(swShardDoc.getValue()));
        setupDatabase(nss.dbName(), ShardId(shard.getName()));
    }

    CollectionType coll(nss,
                        chunks[0].getVersion().epoch(),
                        chunks[0].getVersion().getTimestamp(),
                        Date_t::now(),
                        chunks[0].getCollectionUUID(),
                        shardKey);
    collectionCustomizer(coll);

    ASSERT_OK(insertToConfigCollection(
        operationContext(), NamespaceString::kConfigsvrCollectionsNamespace, coll.toBSON()));

    for (const auto& chunk : chunks) {
        ASSERT_OK(insertToConfigCollection(
            operationContext(), NamespaceString::kConfigsvrChunksNamespace, chunk.toConfigBSON()));
    }

    return coll;
}

StatusWith<ChunkType> ConfigServerTestFixture::getChunkDoc(OperationContext* opCtx,
                                                           const UUID& uuid,
                                                           const BSONObj& minKey,
                                                           const OID& collEpoch,
                                                           const Timestamp& collTimestamp) {

    const auto query = BSON(ChunkType::collectionUUID() << uuid << ChunkType::min(minKey));
    auto doc = findOneOnConfigCollection(opCtx, NamespaceString::kConfigsvrChunksNamespace, query);
    if (!doc.isOK())
        return doc.getStatus();

    return ChunkType::parseFromConfigBSON(doc.getValue(), collEpoch, collTimestamp);
}

StatusWith<ChunkType> ConfigServerTestFixture::getChunkDoc(OperationContext* opCtx,
                                                           const BSONObj& minKey,
                                                           const OID& collEpoch,
                                                           const Timestamp& collTimestamp) {
    auto doc = findOneOnConfigCollection(
        opCtx, NamespaceString::kConfigsvrChunksNamespace, BSON(ChunkType::min(minKey)));
    if (!doc.isOK())
        return doc.getStatus();

    return ChunkType::parseFromConfigBSON(doc.getValue(), collEpoch, collTimestamp);
}

StatusWith<ChunkVersion> ConfigServerTestFixture::getCollectionPlacementVersion(
    OperationContext* opCtx, const NamespaceString& nss) {
    auto collectionDoc =
        findOneOnConfigCollection(opCtx,
                                  NamespaceString::kConfigsvrCollectionsNamespace,
                                  BSON(CollectionType::kNssFieldName << nss.ns_forTest()));
    if (!collectionDoc.isOK())
        return collectionDoc.getStatus();

    const CollectionType coll(collectionDoc.getValue());

    auto chunkDoc =
        findOneOnConfigCollection(opCtx,
                                  NamespaceString::kConfigsvrChunksNamespace,
                                  /*filter=*/BSON(ChunkType::collectionUUID << coll.getUuid()),
                                  /*sort=*/BSON(ChunkType::lastmod << -1));

    if (!chunkDoc.isOK())
        return chunkDoc.getStatus();

    const auto chunkType =
        ChunkType::parseFromConfigBSON(chunkDoc.getValue(), coll.getEpoch(), coll.getTimestamp());
    if (!chunkType.isOK()) {
        return chunkType.getStatus();
    }

    return chunkType.getValue().getVersion();
}

DatabaseType ConfigServerTestFixture::setupDatabase(const DatabaseName& dbName,
                                                    const ShardId& primaryShard,
                                                    const DatabaseVersion& dbVersion) {
    DatabaseType db(dbName, primaryShard, dbVersion);
    ASSERT_OK(catalogClient()->insertConfigDocument(operationContext(),
                                                    NamespaceString::kConfigDatabasesNamespace,
                                                    db.toBSON(),
                                                    defaultMajorityWriteConcernDoNotUse()));
    return db;
}

StatusWith<std::vector<BSONObj>> ConfigServerTestFixture::getIndexes(OperationContext* opCtx,
                                                                     const NamespaceString& ns) {
    auto configShard = getConfigShard();

    auto response = configShard->runCommandWithIndefiniteRetries(
        opCtx,
        ReadPreferenceSetting{ReadPreference::PrimaryOnly},
        ns.dbName(),
        BSON("listIndexes" << ns.coll()),
        Milliseconds(defaultConfigCommandTimeoutMS.load()),
        Shard::RetryPolicy::kIdempotent);
    if (!response.isOK()) {
        return response.getStatus();
    }
    if (!response.getValue().commandStatus.isOK()) {
        return response.getValue().commandStatus;
    }

    auto cursorResponse = CursorResponse::parseFromBSON(response.getValue().response);
    if (!cursorResponse.isOK()) {
        return cursorResponse.getStatus();
    }
    return cursorResponse.getValue().getBatch();
}

std::vector<KeysCollectionDocument> ConfigServerTestFixture::getKeys(OperationContext* opCtx) {
    auto config = getConfigShard();
    auto findStatus = config->exhaustiveFindOnConfig(opCtx,
                                                     kReadPref,
                                                     repl::ReadConcernArgs::kMajority,
                                                     NamespaceString::kKeysCollectionNamespace,
                                                     BSONObj(),
                                                     BSON("expiresAt" << 1),
                                                     boost::none);
    ASSERT_OK(findStatus.getStatus());

    std::vector<KeysCollectionDocument> keys;
    const auto& docs = findStatus.getValue().docs;
    for (const auto& doc : docs) {
        auto key = KeysCollectionDocument::parse(doc, IDLParserContext("keyDoc"));
        keys.push_back(std::move(key));
    }

    return keys;
}

void ConfigServerTestFixture::setupOpObservers() {
    auto opObserverRegistry =
        checked_cast<OpObserverRegistry*>(getServiceContext()->getOpObserver());
    opObserverRegistry->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
    opObserverRegistry->addObserver(std::make_unique<ConfigServerOpObserver>());
}

}  // namespace mongo
