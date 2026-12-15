// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/session/logical_session_id.h"

#include "mongo/base/data_range.h"
#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/crypto/mechanism_scram.h"
#include "mongo/crypto/sha1_block.h"
#include "mongo/crypto/sha256_block.h"
#include "mongo/db/auth/authorization_backend_local.h"
#include "mongo/db/auth/authorization_backend_mock.h"
#include "mongo/db/auth/authorization_client_handle_shard.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/auth/authorization_manager_factory.h"
#include "mongo/db/auth/authorization_manager_factory_mock.h"
#include "mongo/db/auth/authorization_manager_impl.h"
#include "mongo/db/auth/authorization_router_impl.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/restriction_environment.h"
#include "mongo/db/auth/role_name.h"
#include "mongo/db/auth/sasl_options.h"
#include "mongo/db/auth/user.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/db/client.h"
#include "mongo/db/database_name.h"
#include "mongo/db/initialize_operation_session_info.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/service_entry_point_shard_role.h"
#include "mongo/db/service_liaison_mock.h"
#include "mongo/db/session/logical_session_cache.h"
#include "mongo/db/session/logical_session_cache_impl.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/sessions_collection.h"
#include "mongo/db/session/sessions_collection_mock.h"
#include "mongo/db/tenant_id.h"
#include "mongo/platform/atomic.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/transport/mock_session.h"
#include "mongo/transport/session.h"
#include "mongo/transport/transport_layer_mock.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/net/sockaddr.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/internal/hashtable_debug.h>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

class LogicalSessionIdTest : public ServiceContextTest {
public:
    auth::AuthorizationBackendMock* mockBackend;
    transport::TransportLayerMock transportLayer;
    std::shared_ptr<transport::Session> session = transportLayer.createSession();
    ServiceContext::UniqueOperationContext _opCtx;
    AuthorizationSession* authzSession;

    void setUp() override {
        ServiceContextTest::setUp();
        // Initialize the serviceEntryPoint so that DBDirectClient can function.
        getService()->setServiceEntryPoint(std::make_unique<ServiceEntryPointShardRole>());

        // Setup the repl coordinator in standalone mode so we don't need an oplog etc.
        repl::ReplicationCoordinator::set(getServiceContext(),
                                          std::make_unique<repl::ReplicationCoordinatorMock>(
                                              getServiceContext(), repl::ReplSettings()));

        auto session = std::make_shared<transport::MockSession>(
            HostAndPort(), SockAddr(), SockAddr(), nullptr);

        auto globalAuthzManagerFactory = std::make_unique<AuthorizationManagerFactoryMock>();
        AuthorizationManager::set(getService(),
                                  globalAuthzManagerFactory->createShard(getService()));
        AuthorizationManager::get(getService())->setAuthEnabled(true);

        auth::AuthorizationBackendInterface::set(
            getService(), globalAuthzManagerFactory->createBackendInterface(getService()));
        mockBackend = reinterpret_cast<auth::AuthorizationBackendMock*>(
            auth::AuthorizationBackendInterface::get(getService()));

        Client::releaseCurrent();
        Client::initThread(getThreadName(), getServiceContext()->getService(), session);
        authzSession = AuthorizationSession::get(getClient());
        _opCtx = makeOperationContext();

        auto localServiceLiaison =
            std::make_unique<MockServiceLiaison>(std::make_shared<MockServiceLiaisonImpl>());
        auto localSessionsCollection = std::make_unique<MockSessionsCollection>(
            std::make_shared<MockSessionsCollectionImpl>());

        auto localLogicalSessionCache = std::make_unique<LogicalSessionCacheImpl>(
            std::move(localServiceLiaison),
            std::move(localSessionsCollection),
            [](OperationContext*, SessionsCollection&, Date_t) {
                return 0; /* No op*/
            });

        LogicalSessionCache::set(getServiceContext(), std::move(localLogicalSessionCache));
    }

    User* addSimpleUser(UserName un) {
        const auto creds = BSON("SCRAM-SHA-1" << scram::Secrets<SHA1Block>::generateCredentials(
                                    "a", saslGlobalParams.scramSHA1IterationCount.load()));
        ASSERT_OK(mockBackend->insertUserDocument(
            _opCtx.get(),
            BSON("user" << un.getUser() << "db" << un.getDB() << "credentials" << creds << "roles"
                        << BSON_ARRAY(BSON("role" << "readWrite"
                                                  << "db"
                                                  << "test"))),
            BSONObj()));
        ASSERT_OK(authzSession->addAndAuthorizeUser(
            _opCtx.get(), std::make_unique<UserRequestGeneral>(un, boost::none), boost::none));
        return authzSession->lookupUser(un);
    }

    User* addClusterUser(UserName un) {
        const auto creds = BSON("SCRAM-SHA-256" << scram::Secrets<SHA256Block>::generateCredentials(
                                    "a", saslGlobalParams.scramSHA256IterationCount.load()));
        ASSERT_OK(mockBackend->insertUserDocument(
            _opCtx.get(),
            BSON("user" << un.getUser() << "db" << un.getDB() << "credentials" << creds << "roles"
                        << BSON_ARRAY(BSON("role" << "__system"
                                                  << "db"
                                                  << "admin"))),
            BSONObj()));
        ASSERT_OK(authzSession->addAndAuthorizeUser(
            _opCtx.get(), std::make_unique<UserRequestGeneral>(un, boost::none), boost::none));
        return authzSession->lookupUser(un);
    }
};

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithoutPassedUid) {
    auto id = UUID::gen();
    User* user = addSimpleUser(UserName("simple", "test"));

    LogicalSessionFromClient req;
    req.setId(id);

    LogicalSessionId lsid = makeLogicalSessionId(req, _opCtx.get());
    ASSERT_EQ(lsid.getId(), id);
    ASSERT_EQ(lsid.getUid(), user->getDigest());
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithTxnUUID) {
    auto id = UUID::gen();
    auto txnUUID = UUID::gen();
    User* user = addSimpleUser(UserName("simple", "test"));

    LogicalSessionFromClient req;
    req.setId(id);
    req.setTxnUUID(txnUUID);

    LogicalSessionId lsid = makeLogicalSessionId(req, _opCtx.get());
    ASSERT_EQ(lsid.getId(), id);
    ASSERT_EQ(lsid.getUid(), user->getDigest());
    ASSERT_EQ(*lsid.getTxnUUID(), txnUUID);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithTxnNumberWithoutTxnUUID) {
    auto id = UUID::gen();
    TxnNumber txnNumber(35);
    addSimpleUser(UserName("simple", "test"));

    LogicalSessionFromClient req;
    req.setId(id);
    req.setTxnNumber(txnNumber);

    ASSERT_THROWS_CODE(
        makeLogicalSessionId(req, _opCtx.get()), DBException, ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithTxnNumberAndTxnUUID) {
    auto id = UUID::gen();
    TxnNumber txnNumber(35);
    auto txnUUID = UUID::gen();
    User* user = addSimpleUser(UserName("simple", "test"));

    LogicalSessionFromClient req;
    req.setId(id);
    req.setTxnNumber(txnNumber);
    req.setTxnUUID(txnUUID);

    LogicalSessionId lsid = makeLogicalSessionId(req, _opCtx.get());
    ASSERT_EQ(lsid.getId(), id);
    ASSERT_EQ(lsid.getUid(), user->getDigest());
    ASSERT_EQ(*lsid.getTxnNumber(), txnNumber);
    ASSERT_EQ(*lsid.getTxnUUID(), txnUUID);

    // Convert back to LogicalSessionFromClient through OperationSessionInfoFromClient and verify it
    // matches the original LogicalSessionFromClient and LogicalSessionId.
    OperationSessionInfoFromClient osiFromClient{lsid, boost::none};
    auto& req2 = *osiFromClient.getSessionId();

    ASSERT_EQ(req2.getId(), req.getId());
    ASSERT_EQ(*req2.getTxnNumber(), *req.getTxnNumber());
    ASSERT_EQ(*req2.getTxnUUID(), *req.getTxnUUID());

    ASSERT_EQ(req2.getId(), lsid.getId());
    ASSERT_EQ(req2.getUid(), lsid.getUid());
    ASSERT_EQ(*req2.getTxnNumber(), *lsid.getTxnNumber());
    ASSERT_EQ(*req2.getTxnUUID(), *lsid.getTxnUUID());
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithoutPassedUidAndWithoutAuthedUser) {
    auto id = UUID::gen();

    LogicalSessionFromClient req;
    req.setId(id);

    ASSERT_THROWS(makeLogicalSessionId(req, _opCtx.get()), AssertionException);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithPassedUidWithPermissions) {
    auto id = UUID::gen();
    auto uid = SHA256Block{};
    addClusterUser(UserName("cluster", "test"));

    LogicalSessionFromClient req;
    req.setId(id);
    req.setUid(uid);

    LogicalSessionId lsid = makeLogicalSessionId(req, _opCtx.get());

    ASSERT_EQ(lsid.getId(), id);
    ASSERT_EQ(lsid.getUid(), uid);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithOwnUidWithNonImpersonatePermissions) {
    User* user = addSimpleUser(UserName("simple", "test"));
    auto id = UUID::gen();
    auto uid = user->getDigest();

    LogicalSessionFromClient req;
    req.setId(id);
    req.setUid(uid);

    LogicalSessionId lsid = makeLogicalSessionId(req, _opCtx.get());
    ASSERT_EQ(lsid.getId(), id);
    ASSERT_EQ(lsid.getUid(), uid);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithPassedUidWithoutAuthedUser) {
    auto id = UUID::gen();
    auto uid = SHA256Block{};

    LogicalSessionFromClient req;
    req.setId(id);
    req.setUid(uid);

    ASSERT_THROWS(makeLogicalSessionId(req, _opCtx.get()), AssertionException);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithPassedNonMatchingUidWithoutPermissions) {
    auto id = UUID::gen();
    auto uid = SHA256Block{};
    addSimpleUser(UserName("simple", "test"));

    LogicalSessionFromClient req;
    req.setId(id);
    req.setUid(uid);

    ASSERT_THROWS(makeLogicalSessionId(req, _opCtx.get()), AssertionException);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithPassedMatchingUidWithoutPermissions) {
    auto id = UUID::gen();
    User* user = addSimpleUser(UserName("simple", "test"));
    auto uid = user->getDigest();

    LogicalSessionFromClient req;
    req.setId(id);
    req.setUid(uid);

    LogicalSessionId lsid = makeLogicalSessionId(req, _opCtx.get());

    ASSERT_EQ(lsid.getId(), id);
    ASSERT_EQ(lsid.getUid(), uid);
}

TEST_F(LogicalSessionIdTest, GenWithUser) {
    User* user = addSimpleUser(UserName("simple", "test"));
    auto lsid = makeLogicalSessionId(_opCtx.get());

    ASSERT_EQ(lsid.getUid(), user->getDigest());
}

TEST_F(LogicalSessionIdTest, GenWithoutAuthedUser) {
    ASSERT_THROWS(makeLogicalSessionId(_opCtx.get()), AssertionException);
}

OperationSessionInfoFromClient initializeOpSessionInfoWithRequestBody(
    OperationContext* opCtx,
    const BSONObj& requestBody,
    bool requiresAuth,
    bool attachToOpCtx,
    bool isReplSetMemberOrMongos) {
    auto opMsgRequest = OpMsgRequestBuilder::create(
        auth::ValidatedTenancyScope::kNotRequired,
        DatabaseName::createDatabaseName_forTest(boost::none, "test_unused_dbname"),

        requestBody,
        BSONObj());
    auto osi = OperationSessionInfoFromClient::parse(opMsgRequest.body,
                                                     IDLParserContext{"OperationSessionInfo"});
    return initializeOperationSessionInfo(opCtx,
                                          opMsgRequest.getValidatedTenantId(),
                                          osi,
                                          requiresAuth,
                                          attachToOpCtx,
                                          isReplSetMemberOrMongos);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_NoSessionIdNoTransactionNumber) {
    addSimpleUser(UserName("simple", "test"));
    initializeOpSessionInfoWithRequestBody(_opCtx.get(),
                                           BSON("TestCmd" << 1),
                                           /*requiresAuth=*/true,
                                           /*attachToOpCtx=*/true,
                                           /*isReplSetMemberOrMongos=*/true);

    ASSERT(!_opCtx->getLogicalSessionId());
    ASSERT(!_opCtx->getTxnNumber());
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_SessionIdNoTransactionNumber) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid{};
    lsid.setId(UUID::gen());

    initializeOpSessionInfoWithRequestBody(_opCtx.get(),
                                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON()
                                                          << "OtherField"
                                                          << "TestField"),
                                           /*requiresAuth=*/true,
                                           /*attachToOpCtx=*/true,
                                           /*isReplSetMemberOrMongos=*/true);

    ASSERT(_opCtx->getLogicalSessionId());
    ASSERT_EQ(lsid.getId(), _opCtx->getLogicalSessionId()->getId());

    ASSERT(!_opCtx->getTxnNumber());
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_MissingSessionIdWithTransactionNumber) {
    addSimpleUser(UserName("simple", "test"));
    ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(
                           _opCtx.get(),
                           BSON("TestCmd" << 1 << "txnNumber" << 100LL << "OtherField"
                                          << "TestField"),
                           /*requiresAuth=*/true,
                           /*attachToOpCtx=*/true,
                           /*isReplSetMemberOrMongos=*/true),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_SessionIdAndTransactionNumber) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    initializeOpSessionInfoWithRequestBody(_opCtx.get(),
                                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON()
                                                          << "txnNumber" << 100LL << "OtherField"
                                                          << "TestField"),
                                           /*requiresAuth=*/true,
                                           /*attachToOpCtx=*/true,
                                           /*isReplSetMemberOrMongos=*/true);

    ASSERT(_opCtx->getLogicalSessionId());
    ASSERT_EQ(lsid.getId(), _opCtx->getLogicalSessionId()->getId());

    ASSERT(_opCtx->getTxnNumber());
    ASSERT_EQ(100, *_opCtx->getTxnNumber());
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_IsReplSetMemberOrMongosFalse) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(
        initializeOpSessionInfoWithRequestBody(
            _opCtx.get(),
            BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "OtherField"
                           << "TestField"),
            /*requiresAuth=*/true,
            /*attachToOpCtx=*/true,
            /*isReplSetMemberOrMongos=*/false),
        AssertionException,
        ErrorCodes::IllegalOperation);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_IgnoresInfoIfNoCache) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    LogicalSessionCache::set(_opCtx->getServiceContext(), nullptr);

    auto sessionInfo = initializeOpSessionInfoWithRequestBody(
        _opCtx.get(),
        BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "OtherField"
                       << "TestField"),
        /*requiresAuth=*/true,
        /*attachToOpCtx=*/true,
        /*isReplSetMemberOrMongos=*/true);
    ASSERT(sessionInfo.getSessionId() == boost::none);
    ASSERT(sessionInfo.getTxnNumber() == boost::none);
    ASSERT(sessionInfo.getStartTransaction() == boost::none);
    ASSERT(sessionInfo.getAutocommit() == boost::none);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_IgnoresInfoIfDoNotAttachToOpCtx) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    auto sessionInfo = initializeOpSessionInfoWithRequestBody(
        _opCtx.get(),
        BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "OtherField"
                       << "TestField"),
        /*requiresAuth=*/true,
        /*attachToOpCtx=*/false,
        /*isReplSetMemberOrMongos=*/true);

    ASSERT(sessionInfo.getSessionId() == boost::none);
    ASSERT(sessionInfo.getTxnNumber() == boost::none);
    ASSERT(sessionInfo.getStartTransaction() == boost::none);
    ASSERT(sessionInfo.getAutocommit() == boost::none);

    ASSERT(_opCtx->getLogicalSessionId() == boost::none);
    ASSERT(_opCtx->getTxnNumber() == boost::none);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_VerifyUIDEvenIfDoNotAttachToOpCtx) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    auto invalidDigest = SHA256Block::computeHash({ConstDataRange("hacker")});
    lsid.setUid(invalidDigest);

    ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(
                           _opCtx.get(),
                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL),
                           /*requiresAuth=*/true,
                           /*attachToOpCtx=*/false,
                           /*isReplSetMemberOrMongos=*/true),
                       AssertionException,
                       ErrorCodes::Unauthorized);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_SendingInfoFailsInDirectClient) {
    const std::vector<BSONObj> operationSessionParameters{
        {BSON("lsid" << makeLogicalSessionIdForTest().toBSON())},
        {BSON("txnNumber" << 1LL)},
        {BSON("autocommit" << true)},
        {BSON("startTransaction" << true)},
        {BSON("startOrContinueTransaction" << true)}};


    _opCtx->getClient()->setInDirectClient(true);

    for (const auto& param : operationSessionParameters) {
        BSONObjBuilder commandBuilder = BSON("count" << "foo");
        commandBuilder.appendElements(param);

        ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(_opCtx.get(),
                                                                  commandBuilder.obj(),
                                                                  /*requiresAuth=*/true,
                                                                  /*attachToOpCtx=*/true,
                                                                  /*isReplSetMemberOrMongos=*/true),
                           AssertionException,
                           50891);
    }

    _opCtx->getClient()->setInDirectClient(false);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_StartTransactionRequiresAutocommit) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(
                           _opCtx.get(),
                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL
                                          << "startTransaction" << true),
                           /*requiresAuth=*/true,
                           /*attachToOpCtx=*/true,
                           /*isReplSetMemberOrMongos=*/true),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_StartOrContinueTransactionRequiresAutocommit) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(
                           _opCtx.get(),
                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL
                                          << "startOrContinueTransaction" << true),
                           /*requiresAuth=*/true,
                           /*attachToOpCtx=*/true,
                           /*isReplSetMemberOrMongos=*/true),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest, InitializeOperationSessionInfo_StartTransactionFalseNotAllowed) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(
                           _opCtx.get(),
                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL
                                          << "autocommit" << false << "startTransaction" << false),
                           /*requiresAuth=*/true,
                           /*attachToOpCtx=*/true,
                           /*isReplSetMemberOrMongos=*/true),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_StartOrContinueTransactionFalseNotAllowed) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(
        initializeOpSessionInfoWithRequestBody(
            _opCtx.get(),
            BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "autocommit"
                           << false << "startOrContinueTransaction" << false),
            /*requiresAuth=*/true,
            /*attachToOpCtx=*/true,
            /*isReplSetMemberOrMongos=*/true),
        AssertionException,
        ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_StartOrContinueTransactionRequiresInternalClient) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(
        initializeOpSessionInfoWithRequestBody(
            _opCtx.get(),
            BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "autocommit"
                           << false << "startOrContinueTransaction" << true),
            /*requiresAuth=*/true,
            /*attachToOpCtx=*/true,
            /*isReplSetMemberOrMongos=*/true),
        AssertionException,
        ErrorCodes::Unauthorized);
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_StartOrContinueTransactionAllowedForInternalClient) {
    addClusterUser(UserName("cluster", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    auto sessionInfo = initializeOpSessionInfoWithRequestBody(
        _opCtx.get(),
        BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "autocommit"
                       << false << "startOrContinueTransaction" << true),
        /*requiresAuth=*/true,
        /*attachToOpCtx=*/true,
        /*isReplSetMemberOrMongos=*/true);
    ASSERT(sessionInfo.getStartOrContinueTransaction());
    ASSERT_TRUE(sessionInfo.getStartOrContinueTransaction().value());
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_IsServerInitiatedTransactionRequiresInternalClient) {
    addSimpleUser(UserName("simple", "test"));

    // Supplying any value for isServerInitiatedTransaction must be rejected, since either value
    // would let a client choose its own metrics classification.
    for (bool isServerInitiated : {true, false}) {
        LogicalSessionFromClient lsid;
        lsid.setId(UUID::gen());

        ASSERT_THROWS_CODE(
            initializeOpSessionInfoWithRequestBody(
                _opCtx.get(),
                BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL
                               << "autocommit" << false << "startTransaction" << true
                               << "isServerInitiatedTransaction" << isServerInitiated),
                /*requiresAuth=*/true,
                /*attachToOpCtx=*/true,
                /*isReplSetMemberOrMongos=*/true),
            AssertionException,
            ErrorCodes::Unauthorized);
    }
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_IsServerInitiatedTransactionAllowedForInternalClient) {
    addClusterUser(UserName("cluster", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    auto sessionInfo = initializeOpSessionInfoWithRequestBody(
        _opCtx.get(),
        BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL << "autocommit"
                       << false << "startTransaction" << true << "isServerInitiatedTransaction"
                       << true),
        /*requiresAuth=*/true,
        /*attachToOpCtx=*/true,
        /*isReplSetMemberOrMongos=*/true);
    ASSERT(sessionInfo.getIsServerInitiatedTransaction());
    ASSERT_TRUE(sessionInfo.getIsServerInitiatedTransaction().value());
}

TEST_F(LogicalSessionIdTest,
       InitializeOperationSessionInfo_CannotSpecifyBothStartTransactionAndStartOrContinue) {
    addSimpleUser(UserName("simple", "test"));
    LogicalSessionFromClient lsid;
    lsid.setId(UUID::gen());

    ASSERT_THROWS_CODE(initializeOpSessionInfoWithRequestBody(
                           _opCtx.get(),
                           BSON("TestCmd" << 1 << "lsid" << lsid.toBSON() << "txnNumber" << 100LL
                                          << "autocommit" << false << "startTransaction" << true
                                          << "startOrContinueTransaction" << true),
                           /*requiresAuth=*/true,
                           /*attachToOpCtx=*/true,
                           /*isReplSetMemberOrMongos=*/true),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(LogicalSessionIdTest, ConstructorFromClientWithTooLongName) {
    auto id = UUID::gen();

    addSimpleUser(UserName(std::string(kMaximumUserNameLengthForLogicalSessions + 1, 'x'), "test"));

    LogicalSessionFromClient req;
    req.setId(id);

    ASSERT_THROWS(makeLogicalSessionId(req, _opCtx.get()), AssertionException);
}

// Returns a random UUID whose first four bytes are overwritten with 'prefix'.
UUID makeUUIDWithPrefix(uint32_t prefix) {
    auto bytes = UUID::gen().data();
    DataView(reinterpret_cast<char*>(bytes.data())).write<BigEndian<uint32_t>>(prefix);
    return UUID::fromCDR(bytes);
}

LogicalSessionId makeLsidWithId(const UUID& id, const SHA256Block& uid) {
    LogicalSessionId lsid;
    lsid.setId(id);
    lsid.setUid(uid);
    return lsid;
}

TEST(LogicalSessionIdHashTest, HashUsesWholeSessionId) {
    constexpr int kNumIds = 1000;
    const auto uid = SHA256Block::computeHash({});
    LogicalSessionIdHash hasher;

    std::set<size_t> sharedPrefixHashes;
    std::set<size_t> randomHashes;
    for (int i = 0; i < kNumIds; ++i) {
        sharedPrefixHashes.insert(hasher(makeLsidWithId(makeUUIDWithPrefix(0x12345678), uid)));
        randomHashes.insert(hasher(makeLsidWithId(UUID::gen(), uid)));
    }

    ASSERT_GTE(sharedPrefixHashes.size(), size_t{990});
    ASSERT_GTE(randomHashes.size(), size_t{990});
}

TEST(LogicalSessionIdHashTest, ChildSessionHashUsesWholeTxnUUID) {
    constexpr int kNumIds = 1000;
    const auto parentLsid = makeLogicalSessionIdForTest();
    LogicalSessionIdHash hasher;

    std::set<size_t> hashes;
    for (int i = 0; i < kNumIds; ++i) {
        auto lsid = parentLsid;
        lsid.setTxnUUID(makeUUIDWithPrefix(0x12345678));
        hashes.insert(hasher(lsid));
    }

    ASSERT_GTE(hashes.size(), size_t{990});
}

// Child session ids that share a txnUUID must hash differently when their id differs.
TEST(LogicalSessionIdHashTest, ChildSessionHashUsesId) {
    constexpr int kNumIds = 1000;
    const auto uid = SHA256Block::computeHash({});
    const auto txnUUID = UUID::gen();
    LogicalSessionIdHash hasher;

    std::set<size_t> hashes;
    for (int i = 0; i < kNumIds; ++i) {
        auto lsid = makeLsidWithId(UUID::gen(), uid);
        lsid.setTxnUUID(txnUUID);
        hashes.insert(hasher(lsid));
    }

    ASSERT_GTE(hashes.size(), size_t{990});
}

TEST(LogicalSessionIdHashTest, HashUsesUid) {
    constexpr int kNumIds = 1000;
    const auto id = UUID::gen();
    LogicalSessionIdHash hasher;

    std::set<size_t> hashes;
    for (int i = 0; i < kNumIds; ++i) {
        const std::string user = "user" + std::to_string(i);
        hashes.insert(hasher(makeLsidWithId(
            id, SHA256Block::computeHash({ConstDataRange(user.data(), user.size())}))));
    }

    ASSERT_GTE(hashes.size(), size_t{990});
}

// Lookups in a LogicalSessionIdMap must probe about as much for ids sharing a prefix as for random
// ids.
TEST(LogicalSessionIdHashTest, SharedPrefixIdsDoNotLengthenLookups) {
    constexpr int kNumIds = 10000;
    const auto uid = SHA256Block::computeHash({});

    auto meanProbes = [&](auto makeId) {
        LogicalSessionIdMap<int> map;
        for (int i = 0; i < kNumIds; ++i) {
            map.emplace(makeLsidWithId(makeId(), uid), i);
        }
        ASSERT_EQ(map.size(), size_t(kNumIds));
        return absl::container_internal::GetHashtableDebugProbeSummary(map).mean;
    };

    const double randomMean = meanProbes([] { return UUID::gen(); });
    const double sharedPrefixMean = meanProbes([] { return makeUUIDWithPrefix(0x12345678); });

    // Random keys average well under one probe in an abseil table. Colliding keys average about
    // kNumIds / 2 probes, three orders of magnitude above this bound.
    ASSERT_LT(randomMean, 2.0);
    ASSERT_LT(sharedPrefixMean, 2.0);
}

TEST(LogicalSessionIdHashTest, HashIsConsistentAndRespectsUid) {
    const auto id = UUID::gen();
    const auto lsid = makeLsidWithId(id, SHA256Block::computeHash({}));
    LogicalSessionIdHash hasher;
    ASSERT_EQ(hasher(lsid), hasher(lsid));
    ASSERT_EQ(hasher(lsid), hasher(makeLsidWithId(id, SHA256Block::computeHash({}))));

    const std::string otherUser = "other";
    const auto otherUid =
        SHA256Block::computeHash({ConstDataRange(otherUser.data(), otherUser.size())});
    const auto otherLsid = makeLsidWithId(id, otherUid);
    ASSERT_NE(lsid, otherLsid);

    LogicalSessionIdMap<int> map;
    map.emplace(lsid, 1);
    map.emplace(otherLsid, 2);
    ASSERT_EQ(map.size(), 2U);
    ASSERT_EQ(map.at(lsid), 1);
    ASSERT_EQ(map.at(otherLsid), 2);
}

}  // namespace
}  // namespace mongo
