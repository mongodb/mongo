// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/host/document_source_extension_optimizable.h"
#include "mongo/db/extension/host_connector/adapter/logical_agg_stage_adapter.h"
#include "mongo/db/extension/sdk/tests/sdk_test.h"
#include "mongo/db/extension/sdk/tests/shared_test_stages.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/logical.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_sort.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/unittest/unittest.h"

#include <memory>

namespace mongo::extension {

namespace {

// These host-side tests construct SDK adapters (e.g. sdk::ExtensionAggStageAstNodeAdapter) and
// call through them, and SDK status conversion reads the library-wide negotiated capability that
// only get_mongodb_extension() sets in production. Inheriting from sdk::SdkTest establishes that
// version by hand, so each test is self-sufficient regardless of execution order or filtering.
class HostLogicalAggStageAdapterTest : public sdk::SdkTest {
public:
    void setUp() override {
        sdk::SdkTest::setUp();
        _expCtx = make_intrusive<ExpressionContextForTest>();
    }

protected:
    boost::intrusive_ptr<ExpressionContextForTest> _expCtx;
};

TEST_F(HostLogicalAggStageAdapterTest, GetNameFromServerStage) {
    auto sortDs = DocumentSourceSort::create(_expCtx, BSON("a" << 1));

    host_connector::HostLogicalAggStageAdapter adapter(host::LogicalAggStage::make(sortDs.get()),
                                                       kTestCapability);
    LogicalAggStageAPI api(&adapter, kTestCapability);

    ASSERT_EQ(api.getName(), DocumentSourceSort::kStageName);
}

TEST_F(HostLogicalAggStageAdapterTest, GetNameFromExtensionStage) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>());
    auto astHandle = AggStageAstNodeHandle(astNode, sdk::SdkTest::kTestCapability);

    auto extensionDs =
        host::DocumentSourceExtensionOptimizable::create(_expCtx, std::move(astHandle));
    host_connector::HostLogicalAggStageAdapter adapter(
        host::LogicalAggStage::make(extensionDs.get()), kTestCapability);
    LogicalAggStageAPI api(&adapter, kTestCapability);

    ASSERT_EQ(api.getName(), sdk::shared_test_stages::kTransformName);
}

TEST_F(HostLogicalAggStageAdapterTest, GetFilterReturnsEmptyForStageThatHasNoFilter) {
    auto sortDs = DocumentSourceSort::create(_expCtx, BSON("a" << 1));

    host_connector::HostLogicalAggStageAdapter adapter(host::LogicalAggStage::make(sortDs.get()),
                                                       kTestCapability);
    LogicalAggStageAPI api(&adapter, kTestCapability);

    ASSERT_BSONOBJ_EQ(api.getFilter(), BSONObj());
}

TEST_F(HostLogicalAggStageAdapterTest, GetFilterReturnsBSONObjForStageThatHasFilter) {
    auto filterBson = BSON("x" << 42);
    auto matchDs = DocumentSourceMatch::create(filterBson, _expCtx);

    host_connector::HostLogicalAggStageAdapter adapter(host::LogicalAggStage::make(matchDs.get()),
                                                       kTestCapability);
    LogicalAggStageAPI api(&adapter, kTestCapability);

    ASSERT_BSONOBJ_EQ(api.getFilter(), filterBson);
}

TEST(HostLogicalAggStageAdapterStaticTest, DeletedCopyAndMoveConstructors) {
    static_assert(!std::is_copy_constructible_v<host_connector::HostLogicalAggStageAdapter>,
                  "HostLogicalAggStageAdapter should not be copy constructible");
    static_assert(!std::is_move_constructible_v<host_connector::HostLogicalAggStageAdapter>,
                  "HostLogicalAggStageAdapter should not be move constructible");
    static_assert(!std::is_copy_assignable_v<host_connector::HostLogicalAggStageAdapter>,
                  "HostLogicalAggStageAdapter should not be copy assignable");
    static_assert(!std::is_move_assignable_v<host_connector::HostLogicalAggStageAdapter>,
                  "HostLogicalAggStageAdapter should not be move assignable");
}

}  // namespace

}  // namespace mongo::extension
