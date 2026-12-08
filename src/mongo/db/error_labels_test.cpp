// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/error_labels.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/client.h"
#include "mongo/db/commands.h"
#include "mongo/db/curop.h"
#include "mongo/db/error_labels_gen.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/aggregation_request_helper.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/rpc/message.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"

#include <cstdint>
#include <mutex>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

const repl::OpTime kOpTime{Timestamp(10, 10), 10};
const repl::OpTime kLaterOpTime{Timestamp(10, 11), 10};

TEST(IsTransientTransactionErrorTest, WriteConflictIsTransient) {
    ASSERT_TRUE(isTransientTransactionError(
        ErrorCodes::WriteConflict, /*hasWriteConcernError=*/false, /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, LockTimeoutIsTransient) {
    ASSERT_TRUE(isTransientTransactionError(
        ErrorCodes::LockTimeout, /*hasWriteConcernError=*/false, /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, PreparedTransactionInProgressIsTransient) {
    ASSERT_TRUE(isTransientTransactionError(ErrorCodes::PreparedTransactionInProgress,
                                            /*hasWriteConcernError=*/false,
                                            /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, ShardCannotRefreshDueToLocksHeldIsTransient) {
    ASSERT_TRUE(isTransientTransactionError(ErrorCodes::ShardCannotRefreshDueToLocksHeld,
                                            /*hasWriteConcernError=*/false,
                                            /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, StaleDbVersionIsTransient) {
    ASSERT_TRUE(isTransientTransactionError(
        ErrorCodes::StaleDbVersion, /*hasWriteConcernError=*/false, /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, InterruptedDueToReshardingCriticalSectionIsTransient) {
    ASSERT_TRUE(isTransientTransactionError(ErrorCodes::InterruptedDueToReshardingCriticalSection,
                                            /*hasWriteConcernError=*/false,
                                            /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, NetworkErrorsAreTransientBeforeCommit) {
    ASSERT_TRUE(isTransientTransactionError(ErrorCodes::HostUnreachable,
                                            /*hasWriteConcernError=*/false,
                                            /*isCommitOrAbort=*/false));
}

TEST(IsTransientTransactionErrorTest, NetworkErrorsAreNotTransientOnCommit) {
    ASSERT_FALSE(isTransientTransactionError(
        ErrorCodes::HostUnreachable, /*hasWriteConcernError=*/false, /*isCommitOrAbort=*/true));
}

TEST(IsTransientTransactionErrorTest, RetryableWriteErrorsAreNotTransientOnAbort) {
    ASSERT_FALSE(isTransientTransactionError(ErrorCodes::NotWritablePrimary,
                                             /*hasWriteConcernError=*/false,
                                             /*isCommitOrAbort=*/true));
}

TEST(IsTransientTransactionErrorTest,
     NoSuchTransactionWithWriteConcernErrorsAreNotTransientOnCommit) {
    ASSERT_FALSE(isTransientTransactionError(ErrorCodes::NoSuchTransaction,
                                             /*hasWriteConcernError=*/true,
                                             /*isCommitOrAbort=*/true));
}

TEST(IsTransientTransactionErrorTest,
     NoSuchTransactionWithoutWriteConcernErrorsAreTransientOnCommit) {
    ASSERT_TRUE(isTransientTransactionError(ErrorCodes::NoSuchTransaction,
                                            /*hasWriteConcernError=*/false,
                                            /*isCommitOrAbort=*/true));
}

class ErrorLabelBuilderTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();
        _opCtx = makeOperationContext();
    }

    void setCommand(BSONObj cmdObj) const {
        std::lock_guard<Client> clientLock(*opCtx()->getClient());
        CurOp::get(opCtx())->setGenericOpRequestDetails(
            clientLock, _testNss, nullptr, cmdObj, NetworkOp::dbMsg);
    }

    void setGetMore(BSONObj originatingCommand) const {
        setCommand(BSON("getMore" << 1000000ll << "collection" << _testNss.coll()));
        std::lock_guard<Client> lk(*opCtx()->getClient());
        CurOp::get(opCtx())->setOriginatingCommand(lk, originatingCommand);
    }

    const NamespaceString& nss() const {
        return _testNss;
    }

    OperationContext* opCtx() const {
        return _opCtx.get();
    }

private:
    const NamespaceString _testNss =
        NamespaceString::createNamespaceString_forTest("test", "testing");
    ServiceContext::UniqueOperationContext _opCtx;
};

TEST_F(ErrorLabelBuilderTest, NonErrorCodesHaveNoLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "insert";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              boost::none,
                              boost::none,
                              false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              kOpTime,
                              kOpTime);
    ASSERT_FALSE(builder.isTransientTransactionError());
    ASSERT_FALSE(builder.isRetryableWriteError());
    ASSERT_FALSE(builder.isResumableChangeStreamError());
    ASSERT_FALSE(builder.isErrorWithNoWritesPerformed());
}

TEST_F(ErrorLabelBuilderTest, NonTransactionsHaveNoTransientTransactionErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "insert";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConflict,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isTransientTransactionError());
}

TEST_F(ErrorLabelBuilderTest, RetryableWritesHaveNoTransientTransactionErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "insert";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConflict,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isTransientTransactionError());
}

TEST_F(ErrorLabelBuilderTest, NonTransientTransactionErrorsHaveNoTransientTransactionErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    std::string commandName = "commitTransaction";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::NotWritablePrimary,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isTransientTransactionError());
}

TEST_F(ErrorLabelBuilderTest, SystemOverloadedErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "find";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::AdmissionQueueOverflow,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isSystemOverloadedError());
}

TEST_F(ErrorLabelBuilderTest, TransientTransactionErrorsHaveTransientTransactionErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    std::string commandName = "commitTransaction";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::NoSuchTransaction,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isTransientTransactionError());
}

TEST_F(
    ErrorLabelBuilderTest,
    TransientTransactionErrorWithRetryableWriteConcernErrorHasTransientTransactionErrorLabelOnly) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    std::string commandName = "commitTransaction";

    auto transientError = ErrorCodes::WriteConflict;
    auto retryableError = ErrorCodes::InterruptedDueToReplStateChange;
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            commandName,
                                            transientError,
                                            retryableError,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            repl::OpTime{},
                                            repl::OpTime{});

    // Ensure only the TransientTransactionError label is attached so users know to retry the entire
    // transaction.
    BSONArrayBuilder expectedLabelArray;
    expectedLabelArray << ErrorLabel::kTransientTransaction;
    ASSERT_BSONOBJ_EQ(actualErrorLabels, BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
}

TEST_F(ErrorLabelBuilderTest, NonRetryableWritesHaveNoRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "insert";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::NotWritablePrimary,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});

    // Test regular writes.
    ASSERT_FALSE(builder.isRetryableWriteError());

    // Test transaction writes.
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest, NonRetryableWriteErrorsHaveNoRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConflict,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest, IFRFlagRetryHasNoRetryableWriteErrorLabel) {
    // IFRFlagRetry is an internal query-layer kickback handled exclusively by the retryOnWithState
    // handlers. It must not be surfaced to clients as a retryable error, otherwise drivers or the
    // transaction machinery would retry the whole operation.
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "aggregate";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::IFRFlagRetry,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest, RetryableWriteErrorsHaveRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::NotWritablePrimary,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest, NonLocalShutDownErrorsOnMongosDoNotHaveRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::InterruptedAtShutdown,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/true,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest,
       LocalShutDownErrorsOnMongosHaveRetryableWriteErrorLabelInterruptedAtShutdown) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    FailPointEnableBlock failPoint("errorLabelBuilderMockShutdown");
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::InterruptedAtShutdown,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/true,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest,
       LocalShutDownErrorsOnMongosHaveRetryableWriteErrorLabelCallbackCanceled) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    FailPointEnableBlock failPoint("errorLabelBuilderMockShutdown");
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::CallbackCanceled,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/true,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest,
       RetryableWriteErrorsHaveNoRetryableWriteErrorLabelForInternalClients) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::NotWritablePrimary,
                              boost::none,
                              /*isInternalClient=*/true,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest,
       NonRetryableWriteErrorsInWriteConcernErrorsHaveNoRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConcernTimeout,
                              ErrorCodes::WriteConcernTimeout,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest,
       RetryableWriteErrorsInWriteConcernErrorsHaveRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConcernTimeout,
                              ErrorCodes::PrimarySteppedDown,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest, RetryableWriteErrorsOnCommitAbortHaveRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    std::string commandName;

    commandName = "commitTransaction";
    ErrorLabelBuilder commitBuilder(opCtx(),
                                    sessionInfo,
                                    commandName,
                                    ErrorCodes::NotWritablePrimary,
                                    boost::none,
                                    /*isInternalClient=*/false,
                                    /*isMongos=*/false,
                                    /*isComingFromRouter=*/false,
                                    repl::OpTime{},
                                    repl::OpTime{});
    ASSERT_TRUE(commitBuilder.isRetryableWriteError());
    ASSERT_FALSE(commitBuilder.isTransientTransactionError());

    commandName = "clusterCommitTransaction";
    ErrorLabelBuilder clusterCommitBuilder(opCtx(),
                                           sessionInfo,
                                           commandName,
                                           ErrorCodes::NotWritablePrimary,
                                           boost::none,
                                           /*isInternalClient=*/false,
                                           /*isMongos=*/true,
                                           /*isComingFromRouter=*/false,
                                           repl::OpTime{},
                                           repl::OpTime{});
    ASSERT_TRUE(commitBuilder.isRetryableWriteError());
    ASSERT_FALSE(commitBuilder.isTransientTransactionError());

    commandName = "coordinateCommitTransaction";
    ErrorLabelBuilder coordinateCommitBuilder(opCtx(),
                                              sessionInfo,
                                              commandName,
                                              ErrorCodes::NotWritablePrimary,
                                              boost::none,
                                              /*isInternalClient=*/false,
                                              /*isMongos=*/false,
                                              /*isComingFromRouter=*/false,
                                              repl::OpTime{},
                                              repl::OpTime{});
    ASSERT_TRUE(coordinateCommitBuilder.isRetryableWriteError());
    ASSERT_FALSE(commitBuilder.isTransientTransactionError());

    commandName = "abortTransaction";
    ErrorLabelBuilder abortBuilder(opCtx(),
                                   sessionInfo,
                                   commandName,
                                   ErrorCodes::NotWritablePrimary,
                                   boost::none,
                                   /*isInternalClient=*/false,
                                   /*isMongos=*/false,
                                   /*isComingFromRouter=*/false,
                                   repl::OpTime{},
                                   repl::OpTime{});
    ASSERT_TRUE(abortBuilder.isRetryableWriteError());
    ASSERT_FALSE(commitBuilder.isTransientTransactionError());

    commandName = "clusterAbortTransaction";
    ErrorLabelBuilder clusterAbortBuilder(opCtx(),
                                          sessionInfo,
                                          commandName,
                                          ErrorCodes::NotWritablePrimary,
                                          boost::none,
                                          /*isInternalClient=*/false,
                                          /*isMongos=*/true,
                                          /*isComingFromRouter=*/false,
                                          repl::OpTime{},
                                          repl::OpTime{});
    ASSERT_TRUE(commitBuilder.isRetryableWriteError());
    ASSERT_FALSE(commitBuilder.isTransientTransactionError());
}

TEST_F(ErrorLabelBuilderTest,
       CommandsNotFromRouterWithStaleConfigErrorHaveRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::StaleConfig,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest,
       CommandsFromRouterWithStaleConfigErrorShouldNotHaveRetryableWriteErrorLabel) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::StaleConfig,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/true,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isRetryableWriteError());
}

TEST_F(ErrorLabelBuilderTest, NonResumableChangeStreamError) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName;
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::ChangeStreamHistoryLost,
                              boost::none,
                              /*isInternalClient=*/false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/true,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_TRUE(builder.isNonResumableChangeStreamError());
}

TEST_F(ErrorLabelBuilderTest, ResumableChangeStreamErrorAppliesToChangeStreamAggregations) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    // Build the aggregation command and confirm that it parses correctly, so we know that the error
    // is the only factor that determines the success or failure of isResumableChangeStreamError().
    auto cmdObj = BSON("aggregate" << nss().coll() << "pipeline"
                                   << BSON_ARRAY(BSON("$changeStream" << BSONObj())) << "cursor"
                                   << BSONObj() << "$db" << nss().db_forTest());
    auto aggRequest = uassertStatusOK(aggregation_request_helper::parseFromBSONForTests(cmdObj));
    ASSERT_TRUE(LiteParsedPipeline(aggRequest).hasChangeStream());

    for (auto&& errorCode : {ErrorCodes::NetworkTimeout,
                             ErrorCodes::QueryPlanKilled,
                             ErrorCodes::RetryChangeStream,
                             ErrorCodes::FailedToSatisfyReadPreference}) {
        // The label applies to a $changeStream "aggregate" command.
        std::string commandName = "aggregate";
        setCommand(cmdObj);
        ErrorLabelBuilder resumableAggBuilder(opCtx(),
                                              sessionInfo,
                                              commandName,
                                              errorCode,
                                              boost::none,
                                              /*isInternalClient=*/false,
                                              /*isMongos=*/false,
                                              /*isComingFromRouter=*/false,
                                              repl::OpTime{},
                                              repl::OpTime{});
        ASSERT_TRUE(resumableAggBuilder.isResumableChangeStreamError());

        // The label applies to a "getMore" command on a $changeStream cursor.
        commandName = "getMore";
        setGetMore(cmdObj);
        ErrorLabelBuilder resumableGetMoreBuilder(opCtx(),
                                                  sessionInfo,
                                                  commandName,
                                                  errorCode,
                                                  boost::none,
                                                  /*isInternalClient=*/false,
                                                  /*isMongos=*/false,
                                                  /*isComingFromRouter=*/false,
                                                  repl::OpTime{},
                                                  repl::OpTime{});
        ASSERT_TRUE(resumableGetMoreBuilder.isResumableChangeStreamError());
    }
}

TEST_F(ErrorLabelBuilderTest, ResumableChangeStreamErrorDoesNotApplyToNonResumableErrors) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    // Build the aggregation command and confirm that it parses correctly, so we know that the error
    // is the only factor that determines the success or failure of isResumableChangeStreamError().
    auto cmdObj = BSON("aggregate" << nss().coll() << "pipeline"
                                   << BSON_ARRAY(BSON("$changeStream" << BSONObj())) << "cursor"
                                   << BSONObj() << "$db" << nss().db_forTest());
    auto aggRequest = uassertStatusOK(aggregation_request_helper::parseFromBSONForTests(cmdObj));
    ASSERT_TRUE(LiteParsedPipeline(aggRequest).hasChangeStream());

    // The label does not apply to a ChangeStreamFatalError error on a $changeStream aggregation.
    std::string commandName = "aggregate";
    setCommand(cmdObj);
    ErrorLabelBuilder resumableAggBuilder(opCtx(),
                                          sessionInfo,
                                          commandName,
                                          ErrorCodes::ChangeStreamFatalError,
                                          boost::none,
                                          /*isInternalClient=*/false,
                                          /*isMongos=*/false,
                                          /*isComingFromRouter=*/false,
                                          repl::OpTime{},
                                          repl::OpTime{});
    ASSERT_FALSE(resumableAggBuilder.isResumableChangeStreamError());
    // The label does not apply to a ChangeStreamFatalError error on a $changeStream getMore.
    commandName = "getMore";
    setGetMore(cmdObj);
    ErrorLabelBuilder resumableGetMoreBuilder(opCtx(),
                                              sessionInfo,
                                              commandName,
                                              ErrorCodes::ChangeStreamFatalError,
                                              boost::none,
                                              /*isInternalClient=*/false,
                                              /*isMongos=*/false,
                                              /*isComingFromRouter=*/false,
                                              repl::OpTime{},
                                              repl::OpTime{});
    ASSERT_FALSE(resumableGetMoreBuilder.isResumableChangeStreamError());
}

TEST_F(ErrorLabelBuilderTest, ResumableChangeStreamErrorDoesNotApplyToNonChangeStreamAggregations) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    // Build the aggregation command and confirm that it parses correctly, so we know that the error
    // is the only factor that determines the success or failure of isResumableChangeStreamError().
    auto cmdObj =
        BSON("aggregate" << nss().coll() << "pipeline" << BSON_ARRAY(BSON("$match" << BSONObj()))
                         << "cursor" << BSONObj() << "$db" << nss().db_forTest());
    auto aggRequest = uassertStatusOK(aggregation_request_helper::parseFromBSONForTests(cmdObj));
    ASSERT_FALSE(LiteParsedPipeline(aggRequest).hasChangeStream());

    // The label does not apply to a non-$changeStream "aggregate" command.
    std::string commandName = "aggregate";
    setCommand(cmdObj);
    ErrorLabelBuilder nonResumableAggBuilder(opCtx(),
                                             sessionInfo,
                                             commandName,
                                             ErrorCodes::NetworkTimeout,
                                             boost::none,
                                             /*isInternalClient=*/false,
                                             /*isMongos=*/false,
                                             /*isComingFromRouter=*/false,
                                             repl::OpTime{},
                                             repl::OpTime{});
    ASSERT_FALSE(nonResumableAggBuilder.isResumableChangeStreamError());
    // The label does not apply to a "getMore" command on a non-$changeStream cursor.
    commandName = "getMore";
    setGetMore(cmdObj);
    ErrorLabelBuilder nonResumableGetMoreBuilder(opCtx(),
                                                 sessionInfo,
                                                 commandName,
                                                 ErrorCodes::NetworkTimeout,
                                                 boost::none,
                                                 /*isInternalClient=*/false,
                                                 /*isMongos=*/false,
                                                 /*isComingFromRouter=*/false,
                                                 repl::OpTime{},
                                                 repl::OpTime{});
    ASSERT_FALSE(nonResumableGetMoreBuilder.isResumableChangeStreamError());
}

TEST_F(ErrorLabelBuilderTest, ResumableChangeStreamErrorDoesNotApplyToNonAggregations) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    auto cmdObj = BSON("find" << nss().coll() << "filter" << BSONObj());
    // The label does not apply to a "find" command.
    std::string commandName = "find";
    setCommand(cmdObj);
    ErrorLabelBuilder nonResumableFindBuilder(opCtx(),
                                              sessionInfo,
                                              commandName,
                                              ErrorCodes::NetworkTimeout,
                                              boost::none,
                                              /*isInternalClient=*/false,
                                              /*isMongos=*/false,
                                              /*isComingFromRouter=*/false,
                                              repl::OpTime{},
                                              repl::OpTime{});
    ASSERT_FALSE(nonResumableFindBuilder.isResumableChangeStreamError());
    // The label does not apply to a "getMore" command on a "find" cursor.
    commandName = "getMore";
    setGetMore(cmdObj);
    ErrorLabelBuilder nonResumableGetMoreBuilder(opCtx(),
                                                 sessionInfo,
                                                 commandName,
                                                 ErrorCodes::NetworkTimeout,
                                                 boost::none,
                                                 /*isInternalClient=*/false,
                                                 /*isMongos=*/false,
                                                 /*isComingFromRouter=*/false,
                                                 repl::OpTime{},
                                                 repl::OpTime{});
    ASSERT_FALSE(nonResumableGetMoreBuilder.isResumableChangeStreamError());
}

TEST_F(ErrorLabelBuilderTest, NoWritesPerformedLabelApplied) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "find";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConcernTimeout,
                              ErrorCodes::WriteConcernTimeout,
                              false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              kOpTime,
                              kOpTime);
    ASSERT_TRUE(builder.isErrorWithNoWritesPerformed());
}

TEST_F(ErrorLabelBuilderTest, NoWritesPerformedLabelNotAppliedAfterWrite) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConcernTimeout,
                              ErrorCodes::WriteConcernTimeout,
                              false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              kOpTime,
                              kLaterOpTime);
    ASSERT_FALSE(builder.isErrorWithNoWritesPerformed());
}

TEST_F(ErrorLabelBuilderTest, NoWritesPerformedLabelNotAppliedIfUnknown) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "update";
    ErrorLabelBuilder builder(opCtx(),
                              sessionInfo,
                              commandName,
                              ErrorCodes::WriteConcernTimeout,
                              ErrorCodes::WriteConcernTimeout,
                              false,
                              /*isMongos=*/false,
                              /*isComingFromRouter=*/false,
                              repl::OpTime{},
                              repl::OpTime{});
    ASSERT_FALSE(builder.isErrorWithNoWritesPerformed());
}

TEST_F(ErrorLabelBuilderTest, SystemOverloadedErrorLabelApplied) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "find";
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            commandName,
                                            ErrorCodes::AdmissionQueueOverflow,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    BSONArrayBuilder expectedLabelArray;
    expectedLabelArray << ErrorLabel::kSystemOverloadedError;
    ASSERT_BSONOBJ_EQ(actualErrorLabels, BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
}

TEST_F(ErrorLabelBuilderTest, NoWritesPerformedAndRetryableWriteAppliesBothLabels) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    std::string commandName = "update";
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            commandName,
                                            ErrorCodes::NotWritablePrimary,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    BSONArrayBuilder expectedLabelArray;
    expectedLabelArray << ErrorLabel::kRetryableWrite;
    expectedLabelArray << ErrorLabel::kNoWritesPerformed;
    ASSERT_BSONOBJ_EQ(actualErrorLabels, BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
}

TEST_F(ErrorLabelBuilderTest, NoWritesPerformedNotAppliedDuringOrdinaryUpdate) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    std::string commandName = "update";
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            commandName,
                                            ErrorCodes::NotWritablePrimary,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    ASSERT_BSONOBJ_EQ(actualErrorLabels, BSONObj());
}

TEST_F(ErrorLabelBuilderTest, NoWritesPerformedNotAppliedDuringTransientTransactionError) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    std::string commandName = "commitTransaction";
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            commandName,
                                            ErrorCodes::NoSuchTransaction,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    BSONArrayBuilder expectedLabelArray;
    expectedLabelArray << ErrorLabel::kTransientTransaction;
    ASSERT_BSONOBJ_EQ(actualErrorLabels, BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
}

TEST_F(ErrorLabelBuilderTest, ErrorLabelsOverrideAppendsBaseBackoffMS) {
    unittest::ServerParameterGuard backoffMsParameter("externalClientBaseBackoffMS", 123);
    auto expectedErrorLabels =
        BSON_ARRAY(ErrorLabel::kSystemOverloadedError << ErrorLabel::kRetryableError);
    errorLabelsOverride(opCtx()).emplace(expectedErrorLabels);

    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            "find",
                                            ErrorCodes::IngressRequestRateLimitExceeded,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    ASSERT_BSONOBJ_EQ(actualErrorLabels.getObjectField(kErrorLabelsFieldName), expectedErrorLabels);
    ASSERT_EQ(actualErrorLabels.getIntField(kBaseBackoffMSFieldName), 123);
}

TEST_F(ErrorLabelBuilderTest, ErrorLabelsOverrideSkipsBaseBackoffMSWithoutOverload) {
    auto expectedErrorLabels = BSON_ARRAY(ErrorLabel::kRetryableError);

    unittest::ServerParameterGuard backoffMsParameter("externalClientBaseBackoffMS", 123);
    errorLabelsOverride(opCtx()).emplace(expectedErrorLabels);

    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            "find",
                                            ErrorCodes::IngressRequestRateLimitExceeded,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    ASSERT_BSONOBJ_EQ(actualErrorLabels.getObjectField(kErrorLabelsFieldName), expectedErrorLabels);
    ASSERT_FALSE(actualErrorLabels.hasField(kBaseBackoffMSFieldName));
}

TEST_F(ErrorLabelBuilderTest, ErrorLabelsOverrideSkipsBaseBackoffMSWithoutRetryable) {
    auto expectedErrorLabels = BSON_ARRAY(ErrorLabel::kSystemOverloadedError);

    unittest::ServerParameterGuard backoffMsParameter("externalClientBaseBackoffMS", 123);
    errorLabelsOverride(opCtx()).emplace(expectedErrorLabels);

    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            "find",
                                            ErrorCodes::IngressRequestRateLimitExceeded,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    ASSERT_BSONOBJ_EQ(actualErrorLabels.getObjectField(kErrorLabelsFieldName), expectedErrorLabels);
    ASSERT_FALSE(actualErrorLabels.hasField(kBaseBackoffMSFieldName));
}

TEST_F(ErrorLabelBuilderTest, ErrorLabelsOverrideSkipsBaseBackoffMSByDefault) {
    auto expectedErrorLabels = BSONArray();

    unittest::ServerParameterGuard backoffMsParameter("externalClientBaseBackoffMS", 123);
    errorLabelsOverride(opCtx()).emplace(expectedErrorLabels);

    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            "find",
                                            ErrorCodes::IngressRequestRateLimitExceeded,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    ASSERT_BSONOBJ_EQ(actualErrorLabels.getObjectField(kErrorLabelsFieldName), expectedErrorLabels);
    ASSERT_FALSE(actualErrorLabels.hasField(kBaseBackoffMSFieldName));
}

TEST_F(ErrorLabelBuilderTest, ErrorLabelsOverrideSkipsBaseBackoffMSWithoutParameter) {
    auto expectedErrorLabels =
        BSON_ARRAY(ErrorLabel::kSystemOverloadedError << ErrorLabel::kRetryableError);
    errorLabelsOverride(opCtx()).emplace(expectedErrorLabels);

    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    auto actualErrorLabels = getErrorLabels(opCtx(),
                                            sessionInfo,
                                            "find",
                                            ErrorCodes::IngressRequestRateLimitExceeded,
                                            boost::none,
                                            /*isInternalClient=*/false,
                                            /*isMongos=*/false,
                                            /*isComingFromRouter=*/false,
                                            kOpTime,
                                            kOpTime);
    ASSERT_BSONOBJ_EQ(actualErrorLabels.getObjectField(kErrorLabelsFieldName), expectedErrorLabels);
    ASSERT_FALSE(actualErrorLabels.hasField(kBaseBackoffMSFieldName));
}

#ifdef MONGO_CONFIG_STREAMS
// This tests validates stream processing labels that are only applied in special builds with
// the streams module enabled.
TEST_F(ErrorLabelBuilderTest, StreamProcessorErrorLabels) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    sessionInfo.setTxnNumber(1);
    sessionInfo.setAutocommit(false);
    std::string commandName = "streams_startStreamProcessor";

    {
        auto actualErrorLabels = getErrorLabels(opCtx(),
                                                sessionInfo,
                                                commandName,
                                                ErrorCodes::StreamProcessorKafkaConnectionError,
                                                boost::none,
                                                /*isInternalClient=*/false,
                                                /*isMongos=*/false,
                                                /*isComingFromRouter=*/false,
                                                kOpTime,
                                                kOpTime);
        BSONArrayBuilder expectedLabelArray;
        expectedLabelArray << ErrorLabel::kStreamProcessorUserError;
        expectedLabelArray << ErrorLabel::kStreamProcessorRetryableError;
        ASSERT_BSONOBJ_EQ(actualErrorLabels,
                          BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
    }
    {
        auto actualErrorLabels = getErrorLabels(opCtx(),
                                                sessionInfo,
                                                commandName,
                                                ErrorCodes::StreamProcessorWorkerOutOfMemory,
                                                boost::none,
                                                /*isInternalClient=*/false,
                                                /*isMongos=*/false,
                                                /*isComingFromRouter=*/false,
                                                kOpTime,
                                                kOpTime);
        BSONArrayBuilder expectedLabelArray;
        expectedLabelArray << ErrorLabel::kStreamProcessorUserError;
        ASSERT_BSONOBJ_EQ(actualErrorLabels,
                          BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
    }
}

TEST_F(ErrorLabelBuilderTest, StreamProcessorErrorLabelsOnPreviewCommands) {
    OperationSessionInfoFromClient sessionInfo{LogicalSessionFromClient(UUID::gen())};
    for (const auto& commandName : {"streams_previewStream", "streams_getMorePreview"}) {
        auto actualErrorLabels = getErrorLabels(opCtx(),
                                                sessionInfo,
                                                commandName,
                                                ErrorCodes::StreamProcessorInvalidOptions,
                                                boost::none,
                                                /*isInternalClient=*/false,
                                                /*isMongos=*/false,
                                                /*isComingFromRouter=*/false,
                                                kOpTime,
                                                kOpTime);
        BSONArrayBuilder expectedLabelArray;
        expectedLabelArray << ErrorLabel::kStreamProcessorUserError;
        ASSERT_BSONOBJ_EQ(actualErrorLabels,
                          BSON(kErrorLabelsFieldName << expectedLabelArray.arr()));
    }
}
#endif

}  // namespace
}  // namespace mongo
