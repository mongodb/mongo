// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Drift guard between the two places a C API type's capability range is declared.
 *
 * Each C API type declares its range once next to its handle (MONGO_EXTENSION_DECLARE_*_CAPABILITY_
 * BOUNDS), and each adapter that implements it declares its own 'kCapabilityBounds' (required by
 * CApiAdapter in shared/c_api_adapter.h). The two often sit on opposite sides of the host/extension
 * split and cannot see each other. This test target links both sides, so it is where they are
 * compared.
 *
 * When adding an adapter, add it to the list below.
 */

#include "mongo/db/extension/host/aggregation_stage/ast_node.h"
#include "mongo/db/extension/host/aggregation_stage/parse_node.h"
#include "mongo/db/extension/host_connector/adapter/command_execution_context_adapter.h"
#include "mongo/db/extension/host_connector/adapter/executable_agg_stage_adapter.h"
#include "mongo/db/extension/host_connector/adapter/host_portal_adapter.h"
#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"
#include "mongo/db/extension/host_connector/adapter/logger_adapter.h"
#include "mongo/db/extension/host_connector/adapter/logical_agg_stage_adapter.h"
#include "mongo/db/extension/host_connector/adapter/pipeline_dependencies_adapter.h"
#include "mongo/db/extension/host_connector/adapter/pipeline_rewrite_context_adapter.h"
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/extension/host_connector/adapter/query_shape_opts_adapter.h"
#include "mongo/db/extension/host_connector/handle/extension_handle.h"
#include "mongo/db/extension/sdk/aggregation_stage.h"
#include "mongo/db/extension/sdk/command.h"
#include "mongo/db/extension/sdk/command_execution_context_handle.h"
#include "mongo/db/extension/sdk/distributed_plan_logic.h"
#include "mongo/db/extension/sdk/dpl_array_container.h"
#include "mongo/db/extension/sdk/expanded_array_container.h"
#include "mongo/db/extension/sdk/extension_factory.h"
#include "mongo/db/extension/sdk/host_portal.h"
#include "mongo/db/extension/sdk/host_services.h"
#include "mongo/db/extension/sdk/logger.h"
#include "mongo/db/extension/sdk/operation_metrics_adapter.h"
#include "mongo/db/extension/sdk/query_execution_context_handle.h"
#include "mongo/db/extension/sdk/query_shape_opts_handle.h"
#include "mongo/db/extension/shared/byte_buf.h"
#include "mongo/db/extension/shared/extension_status.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/ast_node.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/distributed_plan_logic.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/dpl_array_container.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/executable_agg_stage.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/expanded_array_container.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/logical.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/parse_node.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/stage_descriptor.h"
#include "mongo/db/extension/shared/handle/byte_buf_handle.h"
#include "mongo/db/extension/shared/handle/command/command_descriptor.h"
#include "mongo/db/extension/shared/handle/operation_metrics_handle.h"
#include "mongo/db/extension/shared/handle/pipeline_dependencies_handle.h"
#include "mongo/db/extension/shared/handle/pipeline_rewrite_context_handle.h"
#include "mongo/db/query/compiler/dependency_analysis/dependencies.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <type_traits>

namespace mongo::extension {
namespace {

// Per-version adapters are templates; their bounds do not depend on the instantiation, so the
// latest one stands in for all of them.
constexpr uint32_t kLatestPacked = static_cast<uint32_t>(CapabilityVersion::latestCapability());

template <typename Adapter, typename CType>
constexpr bool kBoundsAgree = Adapter::kCapabilityBounds == capabilityBoundsFor<CType>();

#define ASSERT_ADAPTER_BOUNDS_MATCH(Adapter, CType)                               \
    static_assert(kBoundsAgree<Adapter, CType>,                                   \
                  #Adapter " declares different capability bounds than " #CType); \
    static_assert(std::is_same_v<Adapter::CApi_t, CType>, #Adapter " does not implement " #CType)

// Host adapters.
ASSERT_ADAPTER_BOUNDS_MATCH(host::HostAggStageAstNodeAdapter, ::MongoExtensionAggStageAstNode);
ASSERT_ADAPTER_BOUNDS_MATCH(host::HostAggStageParseNodeAdapter, ::MongoExtensionAggStageParseNode);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::CommandExecutionContextAdapter,
                            ::MongoExtensionCommandExecutionContext);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::HostExecAggStageAdapter, ::MongoExtensionExecAggStage);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::HostLogicalAggStageAdapter,
                            ::MongoExtensionLogicalAggStage);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::HostPortalAdapter, ::MongoExtensionHostPortal);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::HostServicesAdapter<kLatestPacked>,
                            ::MongoExtensionHostServices);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::IdleThreadBlockAdapter,
                            ::MongoExtensionIdleThreadBlock);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::LoggerAdapter<kLatestPacked>, ::MongoExtensionLogger);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::PipelineDependenciesAdapter,
                            ::MongoExtensionPipelineDependencies);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::PipelineRewriteContextAdapter,
                            ::MongoExtensionPipelineRewriteContext);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::QueryExecutionContextAdapter,
                            ::MongoExtensionQueryExecutionContext);
ASSERT_ADAPTER_BOUNDS_MATCH(host_connector::QueryShapeOptsAdapter,
                            ::MongoExtensionHostQueryShapeOpts);

// Extension (SDK) adapters.
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionAdapter, ::MongoExtension);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionAggStageAstNodeAdapter, ::MongoExtensionAggStageAstNode);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionAggStageDescriptorAdapter,
                            ::MongoExtensionAggStageDescriptor);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionAggStageParseNodeAdapter,
                            ::MongoExtensionAggStageParseNode);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionCommandDescriptorAdapter,
                            ::MongoExtensionCommandDescriptor);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionDistributedPlanLogicAdapter,
                            ::MongoExtensionDistributedPlanLogic);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionDPLArrayContainerAdapter,
                            ::MongoExtensionDPLArrayContainer);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionExecAggStageAdapter, ::MongoExtensionExecAggStage);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionExpandedArrayContainerAdapter,
                            ::MongoExtensionExpandedArrayContainer);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::ExtensionLogicalAggStageAdapter, ::MongoExtensionLogicalAggStage);
ASSERT_ADAPTER_BOUNDS_MATCH(sdk::OperationMetricsAdapter, ::MongoExtensionOperationMetrics);

// Adapters shared by both sides.
ASSERT_ADAPTER_BOUNDS_MATCH(ByteBuf, ::MongoExtensionByteBuf);
ASSERT_ADAPTER_BOUNDS_MATCH(ExtensionGenericStatus, ::MongoExtensionStatus);
ASSERT_ADAPTER_BOUNDS_MATCH(ExtensionStatusException, ::MongoExtensionStatus);
ASSERT_ADAPTER_BOUNDS_MATCH(ExtensionStatusOK<kLatestPacked>, ::MongoExtensionStatus);

#undef ASSERT_ADAPTER_BOUNDS_MATCH

// Runtime confirmation that the C API struct sits at offset 0 of the adapter, for the adapters
// that can be constructed without a server context. The layout rules that guarantee this are
// enforced for every adapter at compile time (CApiAdapter).
template <typename CType, typename Adapter>
void assertCApiAtOffsetZero(const Adapter& adapter) {
    ASSERT_EQ(static_cast<const void*>(static_cast<const CType*>(&adapter)),
              static_cast<const void*>(&adapter));
}

TEST(AdapterLayoutTest, CApiStructIsAtOffsetZero) {
    const auto cap = CapabilityVersion::latestCapability();

    assertCApiAtOffsetZero<::MongoExtensionByteBuf>(ByteBuf());
    assertCApiAtOffsetZero<::MongoExtensionStatus>(ExtensionGenericStatus(cap));
    assertCApiAtOffsetZero<::MongoExtensionStatus>(
        ExtensionStatusException(cap, nullptr, MONGO_EXTENSION_STATUS_RUNTIME_ERROR));
    assertCApiAtOffsetZero<::MongoExtensionIdleThreadBlock>(
        host_connector::IdleThreadBlockAdapter("AdapterLayoutTest", cap));
    assertCApiAtOffsetZero<::MongoExtensionPipelineDependencies>(
        host_connector::PipelineDependenciesAdapter(DepsTracker{}, cap));
}

}  // namespace
}  // namespace mongo::extension
