// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/sdk/query_execution_context_handle.h"

#include "mongo/util/str.h"

#include <string_view>

namespace mongo::extension::sdk {

ExtensionGenericStatus QueryExecutionContextAPI::checkForInterrupt() const {
    ExtensionGenericStatus queryStatus{getCapabilityVersion()};
    invokeCAndConvertStatusToException(
        [&]() { return _vtable().check_for_interrupt(get(), &queryStatus); });
    return queryStatus;
}

UnownedOperationMetricsHandle QueryExecutionContextAPI::getMetrics(
    MongoExtensionExecAggStage* execStage) const {

    MongoExtensionOperationMetrics* metrics = nullptr;
    invokeCAndConvertStatusToException(
        [&]() { return _vtable().get_metrics(get(), execStage, &metrics); });

    return UnownedOperationMetricsHandle(metrics, getCapabilityVersion());
}

int64_t QueryExecutionContextAPI::getDeadlineTimestampMs() const {
    int64_t deadlineTimestampMs{0};
    invokeCAndConvertStatusToException(
        [&]() { return _vtable().get_deadline_timestamp_ms(get(), &deadlineTimestampMs); });
    return deadlineTimestampMs;
}

BSONObj QueryExecutionContextAPI::getHostMetrics(
    const std::vector<std::string_view>& metricNames) const {
    std::vector<MongoExtensionByteView> views;
    views.reserve(metricNames.size());
    for (const auto& name : metricNames) {
        views.push_back(stringViewAsByteView(name));
    }

    MongoExtensionByteBuf* buf = nullptr;
    invokeCAndConvertStatusToException(
        [&]() { return _vtable().get_host_metrics(get(), views.data(), views.size(), &buf); });

    // Take ownership of the returned buffer so that it gets cleaned up, then retrieve an owned
    // BSONObj to return to the caller.
    ExtensionByteBufHandle ownedBuf{buf, getCapabilityVersion()};
    return bsonObjFromByteView(ownedBuf->getByteView()).getOwned();
}
void QueryExecutionContextAPI::setBatchSize(uint64_t batchSize) const {
    sdk_uassert(13150704, "setBatchSize requires batchSize > 0", batchSize > 0);
    invokeCAndConvertStatusToException(
        [&]() { return _vtable().set_batch_size(get(), batchSize); });
}

const ::MongoExtensionNamespaceContext* QueryExecutionContextAPI::getResolvedCollectionTarget()
    const {
    sdk_uassert(13847502,
                (str::stream() << "Resolving a collection target requires API version 1.1, but "
                                  "the handle was created with "
                               << getCapabilityVersion().toString()),
                getCapabilityVersion() >= kResolvedCollectionTargetMinCapability);
    const ::MongoExtensionNamespaceContext* target = nullptr;
    invokeCAndConvertStatusToException(
        [&]() { return _vtable().get_resolved_collection_target(get(), &target); });
    sdk_tassert(13847504, "Host returned a null resolved collection target", target != nullptr);
    return target;
}
}  // namespace mongo::extension::sdk
