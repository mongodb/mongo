// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/host_connector/adapter/host_portal_adapter.h"

#include "mongo/db/extension/shared/extension_status.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/stage_descriptor.h"
#include "mongo/db/extension/shared/handle/command/command_descriptor.h"

#include <fmt/format.h>

namespace mongo::extension::host_connector {

::MongoExtensionStatus* HostPortalAdapter::_extRegisterStageDescriptor(
    const MongoExtensionHostPortal* hostPortal,
    const MongoExtensionAggStageDescriptor* stageDesc) noexcept {
    const auto& capability = _capabilityOf(hostPortal);
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            tassert(ErrorCodes::ExtensionError,
                    "Got null stage descriptor during extension registration",
                    stageDesc != nullptr);
            static_cast<const HostPortalAdapter*>(hostPortal)
                ->getImpl()
                .registerStageDescriptor(AggStageDescriptorHandle(stageDesc, capability));
        },
        capability);
}

::MongoExtensionStatus* HostPortalAdapter::_extRegisterStageRules(
    const MongoExtensionHostPortal* hostPortal,
    ::MongoExtensionByteView stageName,
    const ::MongoExtensionPipelineRewriteRule* rules,
    size_t numRules) noexcept {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            const auto& impl = static_cast<const HostPortalAdapter*>(hostPortal)->getImpl();
            impl.registerStageRules(stageName, rules, numRules);
        },
        _capabilityOf(hostPortal));
}

::MongoExtensionStatus* HostPortalAdapter::_extRegisterCommandDescriptor(
    const ::MongoExtensionHostPortal* hostPortal,
    const ::MongoExtensionCommandDescriptor* cmdDesc) noexcept {
    const auto& capability = _capabilityOf(hostPortal);
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            uassert(ErrorCodes::ExtensionError,
                    fmt::format("Extension commands require API version 1.1, but the negotiated "
                                "version is {}",
                                capability.toString()),
                    CommandDescriptorHandle::isSupported(capability));
            tassert(ErrorCodes::ExtensionError,
                    "Got null command descriptor during extension registration",
                    cmdDesc != nullptr);
            static_cast<const HostPortalAdapter*>(hostPortal)
                ->getImpl()
                .registerCommandDescriptor(CommandDescriptorHandle(cmdDesc, capability));
        },
        capability);
}

::MongoExtensionByteView HostPortalAdapter::_extGetOptions(
    const ::MongoExtensionHostPortal* portal) noexcept {
    return stringViewAsByteView(static_cast<const HostPortalAdapter*>(portal)->_extensionOpts);
}

}  // namespace mongo::extension::host_connector
