// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"

#include "mongo/db/database_name_util.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/db/extension/shared/extension_status.h"
#include "mongo/util/assert_util.h"

namespace mongo::extension::host_connector {

ResolvedCollectionTargetAdapter::ResolvedCollectionTargetAdapter(
    const ResolvedCollectionTarget& target)
    : _dbName(DatabaseNameUtil::serialize(target.nss.dbName(),
                                          SerializationContext::stateCommandRequest())),
      _collName(std::string{target.nss.coll()}),
      _sourceCollName(std::string{target.view ? target.view->getResolvedNamespace().coll()
                                              : target.nss.coll()}),
      _uuid(target.uuid ? target.uuid->toString() : std::string{}),
      // ResolvedNamespaceAdapter is neither copyable nor movable, so it is constructed in place
      // from the prvalue returned by fromResolvedNamespace().
      _viewAdapter(target.view
                       ? std::unique_ptr<ResolvedNamespaceAdapter>(new ResolvedNamespaceAdapter(
                             ResolvedNamespaceAdapter::fromResolvedNamespace(*target.view)))
                       : nullptr),
      _api{.namespaceString = {.databaseName = stringViewAsByteView(_dbName),
                               .collectionName = stringViewAsByteView(_collName)},
           .uuidString = stringViewAsByteView(_uuid),
           .resolvedNamespace = _viewAdapter ? &_viewAdapter->getAsBoundaryType() : nullptr,
           .sourceNamespaceString = {.databaseName = stringViewAsByteView(_dbName),
                                     .collectionName = stringViewAsByteView(_sourceCollName)}} {}

MongoExtensionStatus* QueryExecutionContextAdapter::_extCheckForInterrupt(
    const MongoExtensionQueryExecutionContext* ctx, MongoExtensionStatus* queryStatus) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            const auto& execCtx =
                static_cast<const QueryExecutionContextAdapter*>(ctx)->getCtxImpl();
            Status interrupted = execCtx.checkForInterrupt();
            // Populate queryStatus on both paths so a caller that reuses a mutable status cannot
            // observe a stale interruption for a healthy operation.
            auto statusAPI = StatusAPI(queryStatus, _capabilityOf(ctx));
            statusAPI.setCode(interrupted.code());
            statusAPI.setReason(interrupted.reason());
        },
        _capabilityOf(ctx));
}

MongoExtensionStatus* QueryExecutionContextAdapter::_extGetMetrics(
    const MongoExtensionQueryExecutionContext* ctx,
    MongoExtensionExecAggStage* execAggStage,
    MongoExtensionOperationMetrics** metrics) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            const auto& execCtx =
                static_cast<const QueryExecutionContextAdapter*>(ctx)->getCtxImpl();

            auto execStageHandle = UnownedExecAggStageHandle(execAggStage, _capabilityOf(ctx));
            const std::string stageName = std::string(execStageHandle->getName());

            *metrics = execCtx.getMetrics(stageName, execStageHandle).get();
        },
        _capabilityOf(ctx));
}

MongoExtensionStatus* QueryExecutionContextAdapter::_extGetDeadlineTimestampMs(
    const MongoExtensionQueryExecutionContext* ctx, int64_t* deadlineTimestampMs) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            const auto& execCtx =
                static_cast<const QueryExecutionContextAdapter*>(ctx)->getCtxImpl();
            *deadlineTimestampMs = execCtx.getDeadlineTimestampMs();
        },
        _capabilityOf(ctx));
}

MongoExtensionStatus* QueryExecutionContextAdapter::_extGetHostMetrics(
    const MongoExtensionQueryExecutionContext* ctx,
    const MongoExtensionByteView* metricNames,
    uint64_t numMetricNames,
    MongoExtensionByteBuf** result) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            const auto& execCtx =
                static_cast<const QueryExecutionContextAdapter*>(ctx)->getCtxImpl();

            std::vector<std::string> names;
            names.reserve(numMetricNames);
            for (uint64_t i = 0; i < numMetricNames; ++i) {
                names.emplace_back(byteViewAsStringView(metricNames[i]));
            }

            BSONObj metrics = execCtx.getHostMetrics(names);
            // Allocate a buffer on the heap. Ownership is transferred to the caller.
            *result = new ByteBuf(metrics);
        },
        _capabilityOf(ctx));
}
MongoExtensionStatus* QueryExecutionContextAdapter::_extSetBatchSize(
    const MongoExtensionQueryExecutionContext* ctx, uint64_t batchSize) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            auto* adapter = static_cast<const QueryExecutionContextAdapter*>(ctx);
            uassert(
                13150705,
                "setBatchSize is not supported outside of a document results and metadata stream",
                adapter->_dynamicBatchSize);
            uassert(13150706, "batchSize must be greater than 0", batchSize > 0);
            adapter->_dynamicBatchSize->docLimit = static_cast<size_t>(batchSize);
        },
        _capabilityOf(ctx));
}

MongoExtensionStatus* QueryExecutionContextAdapter::_extGetResolvedCollectionTarget(
    const MongoExtensionQueryExecutionContext* ctx,
    const MongoExtensionNamespaceContext** target) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            const auto& execCtx =
                static_cast<const QueryExecutionContextAdapter*>(ctx)->getCtxImpl();
            const auto* targetAdapter = execCtx.getResolvedCollectionTarget();
            uassert(13847500,
                    "Collection target can only be resolved during stage execution.",
                    targetAdapter != nullptr);
            *target = &targetAdapter->getAsBoundaryType();
        },
        _capabilityOf(ctx));
}
}  // namespace mongo::extension::host_connector
