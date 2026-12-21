// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_task_executor.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/persistence/refresh_collection_stats_task.h"
#include "mongo/db/query/compiler/ce/sampling/fetch_and_persist_sample_task.h"
#include "mongo/db/query/compiler/ce/sampling/sample_manager.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/uuid.h"
#include "mongo/util/version/releases.h"

#include <memory>
#include <string_view>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

using ::testing::_;
using ::testing::Field;
using ::testing::InSequence;
using ::testing::Property;
using ::testing::Return;
using ::testing::StrictMock;

class MockSampleManager : public ce::SamplePersistentStatsManager {
public:
    MOCK_METHOD(boost::optional<ce::Sample>,
                tryLoad,
                (OperationContext*, const MultipleCollectionAccessor&, const ce::SampleSpec&),
                (override));
    MOCK_METHOD(StatusWith<ce::PersistedSampleSummary>,
                refresh,
                (OperationContext*, const ce::SampleSpec&),
                (override));
    MOCK_METHOD(Status,
                refreshAllStatsForColl,
                (OperationContext*, const NamespaceStringOrUUID&),
                (override));
};

ce::PersistedSampleSummary makeSummary() {
    return {.samplingMethod = ce::SamplingTechniqueEnum::kRandom,
            .genId = 1,
            .docsPersisted = 1,
            .pagesPersisted = 1,
            .bytesPersisted = 1};
}

class PSAMETaskExecutorTest : public ServiceContextTest {
protected:
    void setUp() override {
        ServiceContextTest::setUp();
        // (Generic FCV reference): The task reads FCV-gated sample size knobs.
        serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);

        // A strict mock fails the test on any call no expectation allows.
        auto sampleManager = std::make_unique<StrictMock<MockSampleManager>>();
        _sampleManager = sampleManager.get();
        _executor = std::make_unique<PSAMETaskExecutor>(std::move(sampleManager));
        _opCtx = makeOperationContext();
    }

    std::unique_ptr<ce::FetchAndPersistSampleTask> makeFetchAndPersistSampleTask(
        std::string_view collName = "Coll") {
        return std::make_unique<ce::FetchAndPersistSampleTask>(ce::makePersistentSampleRequestSpec(
            NamespaceString::createNamespaceString_forTest("TestDB", collName),
            UUID::gen(),
            /*requestedSampleSize=*/10));
    }

    std::unique_ptr<RefreshCollectionStatsTask> makeRefreshCollectionStatsTask() {
        return std::make_unique<RefreshCollectionStatsTask>(NamespaceStringOrUUID(
            DatabaseName::createDatabaseName_forTest(boost::none, "TestDB"), UUID::gen()));
    }

    ServiceContext::UniqueOperationContext _opCtx;
    StrictMock<MockSampleManager>* _sampleManager = nullptr;
    std::unique_ptr<PSAMETaskExecutor> _executor;
};

TEST(FetchAndPersistSampleTaskTest, RequiresExpectedUuid) {
    auto spec = ce::makePersistentSampleRequestSpec(
        NamespaceString::createNamespaceString_forTest("TestDB", "Coll"), UUID::gen(), 10);
    spec.expectedUuid.reset();

    ASSERT_TASSERT_CODE(ce::FetchAndPersistSampleTask(spec), 14124900);
}

TEST_F(PSAMETaskExecutorTest, ForwardsEveryFetchAndPersistSampleTaskToTheSameSampleManager) {
    auto first = makeFetchAndPersistSampleTask("First");
    auto second = makeFetchAndPersistSampleTask("Second");
    {
        InSequence inOrder;
        EXPECT_CALL(*_sampleManager, refresh(_, Field(&ce::SampleSpec::nss, first->spec().nss)))
            .WillOnce(Return(makeSummary()));
        EXPECT_CALL(*_sampleManager, refresh(_, Field(&ce::SampleSpec::nss, second->spec().nss)))
            .WillOnce(Return(Status(ErrorCodes::Interrupted, "interrupted")));
    }

    ASSERT_OK(_executor->run(_opCtx.get(), std::move(first)));
    ASSERT_EQ(_executor->run(_opCtx.get(), std::move(second)), ErrorCodes::Interrupted);
}

TEST_F(PSAMETaskExecutorTest, PropagatesWhatTheSampleManagerThrows) {
    EXPECT_CALL(*_sampleManager, refresh)
        .WillOnce(
            [](OperationContext*, const ce::SampleSpec&) -> StatusWith<ce::PersistedSampleSummary> {
                uasserted(ErrorCodes::Interrupted, "interrupted");
            });

    ASSERT_THROWS_CODE(_executor->run(_opCtx.get(), makeFetchAndPersistSampleTask()),
                       DBException,
                       ErrorCodes::Interrupted);
}

TEST_F(PSAMETaskExecutorTest, ForwardsEveryRefreshCollectionStatsTaskToTheSameSampleManager) {
    auto first = makeRefreshCollectionStatsTask();
    auto second = makeRefreshCollectionStatsTask();
    {
        InSequence inOrder;
        EXPECT_CALL(*_sampleManager,
                    refreshAllStatsForColl(
                        _, Property(&NamespaceStringOrUUID::uuid, first->nssOrUUID().uuid())))
            .WillOnce(Return(Status::OK()));
        EXPECT_CALL(*_sampleManager,
                    refreshAllStatsForColl(
                        _, Property(&NamespaceStringOrUUID::uuid, second->nssOrUUID().uuid())))
            .WillOnce(Return(Status(ErrorCodes::Interrupted, "interrupted")));
    }

    ASSERT_OK(_executor->run(_opCtx.get(), std::move(first)));
    ASSERT_EQ(_executor->run(_opCtx.get(), std::move(second)), ErrorCodes::Interrupted);
}

TEST_F(PSAMETaskExecutorTest, RejectsATaskOfAnUnknownType) {
    class UnknownTask final : public PSAMETask {};

    // The strict mock fails the test if the task reaches the sample manager.
    ASSERT_TASSERT_CODE(_executor->run(_opCtx.get(), std::make_unique<UnknownTask>()), 13542105);
}

TEST_F(PSAMETaskExecutorTest, RequiresATask) {
    ASSERT_TASSERT_CODE(_executor->run(_opCtx.get(), nullptr), 13542107);
}

TEST(PSAMETaskExecutorConstructionTest, RequiresASampleManager) {
    ASSERT_TASSERT_CODE(PSAMETaskExecutor(nullptr), 13542106);
}

}  // namespace
}  // namespace mongo
