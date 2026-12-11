// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/host/query_execution_context.h"

#include "mongo/db/curop.h"
#include "mongo/db/exec/agg/dynamic_batch_size.h"
#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/extension/sdk/query_execution_context_handle.h"
#include "mongo/db/extension/sdk/tests/sdk_test.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/resolved_namespace.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"

#include <string>

namespace mongo::extension {
namespace {

class QueryExecutionContextTestFixture : public sdk::SdkTest {
protected:
    void setUp() override {
        sdk::SdkTest::setUp();
        _opCtx = _testCtx.makeOperationContext();
        _nss = NamespaceString::createNamespaceString_forTest("db", "coll");
        _expCtx =
            make_intrusive<ExpressionContextForTest>(_opCtx.get(), _nss, SerializationContext());
    }

    QueryTestServiceContext _testCtx;
    ServiceContext::UniqueOperationContext _opCtx;
    NamespaceString _nss;
    boost::intrusive_ptr<ExpressionContextForTest> _expCtx;
};

TEST_F(QueryExecutionContextTestFixture, CheckForInterruptOk) {
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_EQ(handle->checkForInterrupt(), ExtensionGenericStatus(kTestCapability));
}

TEST_F(QueryExecutionContextTestFixture, CheckForInterruptDefaultKillCode) {
    _opCtx->markKilled();

    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);
    auto status = handle->checkForInterrupt();

    ASSERT_EQ(handle->checkForInterrupt(),
              ExtensionGenericStatus(
                  ErrorCodes::Interrupted, "operation was interrupted", kTestCapability));
}

TEST_F(QueryExecutionContextTestFixture, CheckForInterruptCustomKillCode) {
    ErrorCodes::Error customKillCode = ErrorCodes::Error(11098301);
    _opCtx->markKilled(customKillCode);

    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_EQ(handle->checkForInterrupt(),
              ExtensionGenericStatus(customKillCode, "operation was interrupted", kTestCapability));
}

TEST_F(QueryExecutionContextTestFixture, CheckForInterruptAlwaysPopulatesOkStatus) {
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);

    // check_for_interrupt must overwrite a pre-populated status with OK when the operation has not
    // been interrupted.
    ExtensionGenericStatus opStatus(ErrorCodes::BadValue, "stale", kTestCapability);

    auto* hostStatus = adapter.vtable->check_for_interrupt(&adapter, &opStatus);
    ASSERT(hostStatus);
    ASSERT_EQ(opStatus, ExtensionGenericStatus(kTestCapability));
    hostStatus->vtable->destroy(hostStatus);
}

TEST_F(QueryExecutionContextTestFixture, CheckForInterruptAlwaysPopulatesKilledStatus) {
    _opCtx->markKilled(ErrorCodes::Interrupted);

    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);

    // check_for_interrupt must overwrite a pre-populated status with the kill code.
    ExtensionGenericStatus opStatus(ErrorCodes::BadValue, "stale", kTestCapability);

    auto* hostStatus = adapter.vtable->check_for_interrupt(&adapter, &opStatus);
    ASSERT(hostStatus);
    ASSERT_EQ(opStatus,
              ExtensionGenericStatus(
                  ErrorCodes::Interrupted, "operation was interrupted", kTestCapability));
    hostStatus->vtable->destroy(hostStatus);
}

TEST_F(QueryExecutionContextTestFixture, CheckForDeadline) {
    _opCtx->setDeadlineAfterNowBy(Seconds{5}, ErrorCodes::ExceededTimeLimit);
    const auto deadlineTimestampMs = _opCtx->getDeadline().asInt64();
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_EQ(handle->getDeadlineTimestampMs(), deadlineTimestampMs);
}

TEST_F(QueryExecutionContextTestFixture, GetDeadlineTimestampMsWhenNoDeadline) {
    // Do not set a deadline; OperationContext defaults to Date_t::max() (no deadline).
    const auto deadlineTimestampMs = _opCtx->getDeadline().asInt64();
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_EQ(handle->getDeadlineTimestampMs(), deadlineTimestampMs);
    ASSERT_EQ(handle->getDeadlineTimestampMs(), std::numeric_limits<int64_t>::max());
}

TEST_F(QueryExecutionContextTestFixture, GetHostMetricsEmpty) {
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    BSONObj result = handle->getHostMetrics({});
    ASSERT_TRUE(result.isEmpty());
}

TEST_F(QueryExecutionContextTestFixture, GetHostMetricsKnownFieldNotPopulated) {
    // Request a known OpDebug field that is not populated (searchIdLookupMetrics is null).
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    BSONObj result = handle->getHostMetrics({"docsSeenByIdLookup"});
    // The field is known but not populated — it should not appear in the result.
    ASSERT_FALSE(result.hasField("docsSeenByIdLookup"));
}

TEST_F(QueryExecutionContextTestFixture, GetHostMetricsPopulatedFields) {
    // Populate searchIdLookupMetrics on the current operation's OpDebug.
    auto& opDebug = CurOp::get(_opCtx.get())->debug();
    opDebug.searchIdLookupMetrics = std::make_shared<OpDebug::SearchIdLookupMetrics>();
    opDebug.searchIdLookupMetrics->incrementDocsSeenByIdLookup();
    opDebug.searchIdLookupMetrics->incrementDocsSeenByIdLookup();
    opDebug.searchIdLookupMetrics->incrementDocsReturnedByIdLookup();

    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    BSONObj result = handle->getHostMetrics({"docsSeenByIdLookup", "docsReturnedByIdLookup"});
    ASSERT_EQ(result["docsSeenByIdLookup"].Long(), 2LL);
    ASSERT_EQ(result["docsReturnedByIdLookup"].Long(), 1LL);
}

TEST_F(QueryExecutionContextTestFixture, GetHostMetricsUnknownFieldThrows) {
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    // Requesting an unknown metric name must throw a DBException.
    ASSERT_THROWS(handle->getHostMetrics({"thisMetricDoesNotExist"}), DBException);
}

class QueryExecutionContextVTableDeathTest : public sdk::SdkTest {};

DEATH_TEST_F(QueryExecutionContextVTableDeathTest, InvalidCheckForInterrupt, "11098300") {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.check_for_interrupt = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable, kTestCapability);
};

DEATH_TEST_F(QueryExecutionContextVTableDeathTest, InvalidGetMetrics, "11213507") {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.get_metrics = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable, kTestCapability);
};

DEATH_TEST_F(QueryExecutionContextVTableDeathTest, InvalidGetDeadlineTimestampMs, "11646100") {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.get_deadline_timestamp_ms = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable, kTestCapability);
};

DEATH_TEST_F(QueryExecutionContextVTableDeathTest, InvalidGetHostMetrics, "12199900") {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.get_host_metrics = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable, kTestCapability);
};

DEATH_TEST_F(QueryExecutionContextVTableDeathTest, InvalidSetBatchSize, "13150703") {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.set_batch_size = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable, kTestCapability);
};

TEST_F(QueryExecutionContextTestFixture, ThrowsErrorWhenBatchSizeSetToZero) {
    exec::agg::DynamicBatchSize dbs;
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(
        std::move(wrappedCtx), kTestCapability, &dbs);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_THROWS_CODE(handle->setBatchSize(0), DBException, 13150704);
}

TEST_F(QueryExecutionContextTestFixture, AdapterRejectsZeroBatchSize) {
    exec::agg::DynamicBatchSize dbs;
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(
        std::move(wrappedCtx), kTestCapability, &dbs);

    auto* status = adapter.vtable->set_batch_size(&adapter, 0);
    ASSERT(status);
    ASSERT_EQ(status->vtable->get_code(status), 13150706);
    status->vtable->destroy(status);
}

TEST_F(QueryExecutionContextTestFixture, SetBatchSizeWithoutDynamicBatchSizeThrows) {
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(_expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_THROWS_CODE(handle->setBatchSize(1), DBException, 13150705);
}

DEATH_TEST_F(QueryExecutionContextVTableDeathTest, InvalidGetResolvedCollectionTarget, "13847501") {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.get_resolved_collection_target = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable, kTestCapability);
};

TEST_F(QueryExecutionContextTestFixture, ResolvedCollectionTargetSlotNotRequiredBelow11) {
    auto vtable = mongo::extension::host_connector::QueryExecutionContextAdapter::getVTable();
    vtable.get_resolved_collection_target = nullptr;
    sdk::QueryExecutionContextAPI::assertVTableConstraints(vtable,
                                                           CapabilityVersion::legacyCapability());
}

std::string byteViewString(const MongoExtensionByteView& view) {
    return std::string(byteViewAsStringView(view));
}

/**
 * Serves 'target' to the execution context the way ExtensionStage does, counting how often the
 * context asks for it.
 */
class TargetResolverFixture : public QueryExecutionContextTestFixture {
protected:
    host::QueryExecutionContext::TargetResolver makeResolver(
        host_connector::ResolvedCollectionTarget target) {
        _target = std::move(target);
        return [this]() -> const host_connector::ResolvedCollectionTargetAdapter& {
            ++_resolveCalls;
            if (!_adapter) {
                _adapter =
                    std::make_unique<host_connector::ResolvedCollectionTargetAdapter>(*_target);
            }
            return *_adapter;
        };
    }

    boost::optional<host_connector::ResolvedCollectionTarget> _target;
    std::unique_ptr<host_connector::ResolvedCollectionTargetAdapter> _adapter;
    int _resolveCalls = 0;
};

TEST_F(TargetResolverFixture, ResolvedCollectionTargetForCollection) {
    const auto uuid = UUID::gen();
    host_connector::QueryExecutionContextAdapter adapter(
        std::make_unique<host::QueryExecutionContext>(_expCtx.get(),
                                                      makeResolver({.nss = _nss, .uuid = uuid})),
        kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    const auto* target = handle->getResolvedCollectionTarget();
    ASSERT_EQ(byteViewString(target->namespaceString.databaseName), "db");
    ASSERT_EQ(byteViewString(target->namespaceString.collectionName), "coll");
    ASSERT_EQ(byteViewString(target->sourceNamespaceString.collectionName), "coll");
    ASSERT_EQ(byteViewString(target->uuidString), uuid.toString());
    ASSERT_EQ(target->resolvedNamespace, nullptr);
}

TEST_F(TargetResolverFixture, ResolvedCollectionTargetForView) {
    const auto uuid = UUID::gen();
    const auto viewNss = NamespaceString::createNamespaceString_forTest("db", "view");
    const std::vector<BSONObj> viewPipeline{BSON("$match" << BSON("a" << 1))};
    host_connector::QueryExecutionContextAdapter adapter(
        std::make_unique<host::QueryExecutionContext>(
            _expCtx.get(),
            makeResolver({.nss = viewNss,
                          .uuid = uuid,
                          .view = ResolvedNamespace(viewNss, _nss, viewPipeline, BSONObj())})),
        kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    const auto* target = handle->getResolvedCollectionTarget();
    ASSERT_EQ(byteViewString(target->namespaceString.collectionName), "view");
    ASSERT_EQ(byteViewString(target->sourceNamespaceString.collectionName), "coll");
    ASSERT_EQ(byteViewString(target->uuidString), uuid.toString());
    ASSERT_NE(target->resolvedNamespace, nullptr);
    ASSERT_EQ(byteViewString(target->resolvedNamespace->viewNamespace.collectionName), "view");
    ASSERT_EQ(target->resolvedNamespace->viewPipelineLen, 1U);
    ASSERT_BSONOBJ_EQ(bsonObjFromByteView(target->resolvedNamespace->viewPipeline[0]),
                      viewPipeline[0]);
}

TEST_F(TargetResolverFixture, ResolvedCollectionTargetReportsMissingCollection) {
    host_connector::QueryExecutionContextAdapter adapter(
        std::make_unique<host::QueryExecutionContext>(_expCtx.get(), makeResolver({.nss = _nss})),
        kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    const auto* target = handle->getResolvedCollectionTarget();
    ASSERT_EQ(byteViewString(target->namespaceString.collectionName), "coll");
    ASSERT_TRUE(byteViewString(target->uuidString).empty());
}

TEST_F(TargetResolverFixture, ResolvedCollectionTargetIsResolvedOnlyOnDemand) {
    host_connector::QueryExecutionContextAdapter adapter(
        std::make_unique<host::QueryExecutionContext>(_expCtx.get(), makeResolver({.nss = _nss})),
        kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);
    ASSERT_EQ(_resolveCalls, 0);

    handle->getResolvedCollectionTarget();
    ASSERT_EQ(_resolveCalls, 1);
}

TEST_F(QueryExecutionContextTestFixture, ResolvedCollectionTargetUnavailableWithoutResolver) {
    host_connector::QueryExecutionContextAdapter adapter(
        std::make_unique<host::QueryExecutionContext>(_expCtx.get()), kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, kTestCapability);

    ASSERT_THROWS_CODE(handle->getResolvedCollectionTarget(), DBException, 13847500);
}

TEST_F(TargetResolverFixture, ResolvedCollectionTargetRequiresCapability11) {
    host_connector::QueryExecutionContextAdapter adapter(
        std::make_unique<host::QueryExecutionContext>(_expCtx.get(), makeResolver({.nss = _nss})),
        kTestCapability);
    sdk::QueryExecutionContextHandle handle(&adapter, CapabilityVersion::legacyCapability());

    ASSERT_THROWS_CODE(handle->getResolvedCollectionTarget(), DBException, 13847502);
    // The gate fires before the host is called, so nothing is resolved.
    ASSERT_EQ(_resolveCalls, 0);
}

}  // namespace
}  // namespace mongo::extension
