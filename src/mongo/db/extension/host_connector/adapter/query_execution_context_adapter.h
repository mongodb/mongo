// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/exec/agg/dynamic_batch_size.h"
#include "mongo/db/extension/host_connector/adapter/execution_context_base.h"
#include "mongo/db/extension/host_connector/adapter/resolved_namespace_adapter.h"
#include "mongo/db/extension/public/api.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/executable_agg_stage.h"
#include "mongo/db/extension/shared/handle/operation_metrics_handle.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/resolved_namespace.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <string>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::extension::host_connector {

/**
 * Host-side representation of the collection that an extension aggregation stage's namespace
 * resolves to. 'nss' is the namespace the user ran the stage against, 'uuid' is unset when the
 * collection does not exist, and 'view' is set when 'nss' is a view.
 */
struct ResolvedCollectionTarget {
    NamespaceString nss;
    boost::optional<UUID> uuid;
    boost::optional<ResolvedNamespace> view;
};

/**
 * Converts a ResolvedCollectionTarget into the boundary type
 * ::MongoExtensionNamespaceContext. Owns the memory backing the boundary type's views, so
 * the adapter must outlive the boundary type returned by getAsBoundaryType().
 */
class ResolvedCollectionTargetAdapter {
public:
    explicit ResolvedCollectionTargetAdapter(const ResolvedCollectionTarget& target);

    const ::MongoExtensionNamespaceContext& getAsBoundaryType() const {
        return _api;
    }

private:
    ResolvedCollectionTargetAdapter(const ResolvedCollectionTargetAdapter&) = delete;
    ResolvedCollectionTargetAdapter(ResolvedCollectionTargetAdapter&&) = delete;
    ResolvedCollectionTargetAdapter& operator=(const ResolvedCollectionTargetAdapter&) = delete;
    ResolvedCollectionTargetAdapter& operator=(ResolvedCollectionTargetAdapter&&) = delete;

    const std::string _dbName;
    const std::string _collName;
    const std::string _sourceCollName;
    const std::string _uuid;
    const std::unique_ptr<ResolvedNamespaceAdapter> _viewAdapter;

    const ::MongoExtensionNamespaceContext _api;
};

/**
 * QueryExecutionContextBase defines the abstract interface for query execution context
 * that extensions need to access during pipeline execution. It extends ExecutionContextBase
 * (interrupt checks and deadline) with query-specific functionality:
 * - Retrieve operation metrics and debugging information for specific aggregation stages
 *
 * Concrete implementations of this interface provide the bridge between the extension
 * framework and the host process's query execution state, encapsulating access to
 * OperationContext and operation debugging information.
 *
 * Implementations of this interface should be wrapped by QueryExecutionContextAdapter
 * for exposure to the public extension API.
 */
class QueryExecutionContextBase : public ExecutionContextBase {
public:
    QueryExecutionContextBase() = default;
    ~QueryExecutionContextBase() override = default;
    virtual UnownedOperationMetricsHandle getMetrics(
        const std::string& stageName, const UnownedExecAggStageHandle& execStage) const = 0;
    virtual BSONObj getHostMetrics(const std::vector<std::string>& metricNames) const = 0;

    /**
     * Returns the collection target that the stage's namespace resolves to, resolving it on the
     * first call. Returns nullptr if this context cannot resolve a target.
     */
    virtual const ResolvedCollectionTargetAdapter* getResolvedCollectionTarget() const {
        return nullptr;
    }
};

/**
 * QueryExecutionContextAdapter is an adapter to ::MongoExtensionQueryExecutionContext,
 * providing host expression context methods to extensions.
 */
class QueryExecutionContextAdapter final : public ::MongoExtensionQueryExecutionContext {
public:
    QueryExecutionContextAdapter(std::unique_ptr<QueryExecutionContextBase> ctx,
                                 const CapabilityVersion& capability,
                                 exec::agg::DynamicBatchSize* dynamicBatchSize = nullptr)
        : ::MongoExtensionQueryExecutionContext{&VTABLE},
          _ctx(std::move(ctx)),
          _capability(capability),
          _dynamicBatchSize(dynamicBatchSize) {
        tassert(11417100, "Provided QueryExecutionContextBase is null", _ctx != nullptr);
    }

    QueryExecutionContextAdapter(const QueryExecutionContextAdapter&) = delete;
    QueryExecutionContextAdapter& operator=(const QueryExecutionContextAdapter&) = delete;
    QueryExecutionContextAdapter(QueryExecutionContextAdapter&&) = delete;
    QueryExecutionContextAdapter& operator=(QueryExecutionContextAdapter&&) = delete;

    const QueryExecutionContextBase& getCtxImpl() const {
        return *_ctx;
    }

    static ::MongoExtensionQueryExecutionContextVTable getVTable() {
        return VTABLE;
    }

    constexpr const CapabilityVersion& getCapabilityVersion() const {
        return _capability;
    }

private:
    static const CapabilityVersion& _capabilityOf(
        const ::MongoExtensionQueryExecutionContext* ctx) noexcept {
        return static_cast<const QueryExecutionContextAdapter*>(ctx)->_capability;
    }

    static MongoExtensionStatus* _extCheckForInterrupt(
        const MongoExtensionQueryExecutionContext* ctx, MongoExtensionStatus* queryStatus) noexcept;

    static MongoExtensionStatus* _extGetMetrics(const MongoExtensionQueryExecutionContext* ctx,
                                                MongoExtensionExecAggStage* execAggStage,
                                                MongoExtensionOperationMetrics** metrics) noexcept;

    static MongoExtensionStatus* _extGetDeadlineTimestampMs(
        const MongoExtensionQueryExecutionContext* ctx, int64_t* deadlineTimestampMs) noexcept;

    static MongoExtensionStatus* _extGetHostMetrics(const MongoExtensionQueryExecutionContext* ctx,
                                                    const MongoExtensionByteView* metricNames,
                                                    uint64_t numMetricNames,
                                                    MongoExtensionByteBuf** result) noexcept;

    static MongoExtensionStatus* _extSetBatchSize(const MongoExtensionQueryExecutionContext* ctx,
                                                  uint64_t batchSize) noexcept;

    static MongoExtensionStatus* _extGetResolvedCollectionTarget(
        const MongoExtensionQueryExecutionContext* ctx,
        const MongoExtensionNamespaceContext** target) noexcept;

    static constexpr ::MongoExtensionQueryExecutionContextVTable VTABLE = {
        .check_for_interrupt = &_extCheckForInterrupt,
        .get_metrics = &_extGetMetrics,
        .get_deadline_timestamp_ms = &_extGetDeadlineTimestampMs,
        .get_host_metrics = &_extGetHostMetrics,
        .set_batch_size = &_extSetBatchSize,
        .get_resolved_collection_target = &_extGetResolvedCollectionTarget};

    std::unique_ptr<QueryExecutionContextBase> _ctx;
    const CapabilityVersion _capability;
    exec::agg::DynamicBatchSize* _dynamicBatchSize{nullptr};
};

}  // namespace mongo::extension::host_connector
