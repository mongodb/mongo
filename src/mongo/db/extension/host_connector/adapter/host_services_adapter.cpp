// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"

#include "mongo/db/extension/host/aggregation_stage/ast_node.h"
#include "mongo/db/extension/host/aggregation_stage/parse_node.h"
#include "mongo/db/extension/host/query_execution_context.h"
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/extension/public/extension_error_types_gen.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/db/extension/shared/extension_status.h"
#include "mongo/db/pipeline/document_source_internal_document_results_and_metadata.h"
#include "mongo/db/pipeline/search/document_source_internal_search_id_lookup.h"
#include "mongo/db/pipeline/search/lite_parsed_internal_search_id_lookup.h"

#include <string_view>

namespace mongo::extension::host_connector {

namespace {
/**
 * Throws with 'code' and 'message' unless 'specObj' is a well-formed single-stage spec of the form
 * {<stageName>: {...}}.
 */
void uassertWellFormedStageSpec(const BSONObj& specObj,
                                std::string_view stageName,
                                int code,
                                std::string_view message) {
    uassert(code,
            message,
            specObj.nFields() == 1 && specObj.firstElementFieldNameStringData() == stageName &&
                specObj.firstElementType() == BSONType::object);
}
}  // namespace

::MongoExtensionStatus* detail::userAsserted(::MongoExtensionByteView structuredErrorMessage,
                                             const CapabilityVersion& capability) {
    // We throw the exception here so that we get a stack trace that looks like a host exception but
    // originates from within the extension, so that we have a complete stack trace for diagnostic
    // information. At the same time, we are not allowed to throw an exception across the API
    // boundary, so we immediately convert this to a MongoExtensionStatus. It will be rethrown after
    // being passed through the boundary.
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            BSONObj errorBson = bsonObjFromByteView(structuredErrorMessage);
            auto exceptionInfo = mongo::extension::ExtensionExceptionInformation::parse(
                errorBson, IDLParserContext("extUassert"));

            // Call the host's uassert implementation.
            uasserted(exceptionInfo.getErrorCode(), exceptionInfo.getMessage());
        },
        capability);
}

::MongoExtensionStatus* detail::tripwireAsserted(::MongoExtensionByteView structuredErrorMessage,
                                                 const CapabilityVersion& capability) {
    // We follow the same throw-then-catch pattern here as in _extUserAsserted, for the same
    // reasons.
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            BSONObj errorBson = bsonObjFromByteView(structuredErrorMessage);
            auto exceptionInfo = mongo::extension::ExtensionExceptionInformation::parse(
                errorBson, IDLParserContext("extTassert"));

            // Call the host's tassert implementation.
            tasserted(exceptionInfo.getErrorCode(),
                      "Extension encountered error: " + std::string{exceptionInfo.getMessage()});
        },
        capability);
}

::MongoExtensionStatus* detail::createHostAggStageParseNode(
    ::MongoExtensionByteView spec,
    ::MongoExtensionAggStageParseNode** node,
    const CapabilityVersion& capability) {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            *node = nullptr;
            auto parseNode = std::make_unique<host::AggStageParseNode>(bsonObjFromByteView(spec));
            *node = static_cast<::MongoExtensionAggStageParseNode*>(
                new host::HostAggStageParseNodeAdapter(std::move(parseNode), capability));
        },
        capability);
}

::MongoExtensionStatus* detail::createIdLookup(::MongoExtensionByteView bsonSpec,
                                               ::MongoExtensionAggStageAstNode** node,
                                               const CapabilityVersion& capability) {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            *node = nullptr;
            BSONObj specObj = bsonObjFromByteView(bsonSpec).getOwned();

            uassertWellFormedStageSpec(
                specObj,
                DocumentSourceInternalSearchIdLookUp::kStageName,
                11134200,
                "create_id_lookup requires a well-formed $_internalSearchIdLookup");

            // Extract the inner spec object from the full stage BSON.
            auto innerSpec = specObj.firstElement().Obj().getOwned();
            auto spec = DocumentSourceIdLookupSpec::parseOwned(
                std::move(innerSpec),
                IDLParserContext(DocumentSourceInternalSearchIdLookUp::kStageName));

            // Use the full stage BSON element for the LiteParsed constructor.
            auto liteParsed = std::make_unique<LiteParsedInternalSearchIdLookUp>(std::move(spec));
            liteParsed->makeOwned();

            *node =
                static_cast<::MongoExtensionAggStageAstNode*>(new host::HostAggStageAstNodeAdapter(
                    std::make_unique<host::IdLookupAstNode>(std::move(liteParsed)), capability));
        },
        capability);
}

::MongoExtensionStatus* detail::createDocumentResultsAndMetadata(
    ::MongoExtensionByteView bsonSpec,
    ::MongoExtensionDocResultsDPLCallback dplCallback,
    void* dplCallbackUserData,
    void (*dplCallbackDestroy)(void*),
    ::MongoExtensionAggStageAstNode** node,
    const CapabilityVersion& capability) {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() {
            *node = nullptr;

            // Wrap the raw C callback and destroy hook into std::function up front, before anything
            // that can throw, so the deleter runs exactly once even when stage-spec parsing or
            // validation below fails (otherwise a malformed bsonSpec would leak userData).
            host::DPLCallbackOwner::CallbackInvoker invoker;
            if (dplCallback) {
                invoker = [dplCallback, dplCallbackUserData, capability](
                              ExpressionContext* expCtx,
                              ::MongoExtensionByteBuf** rawSort,
                              ::MongoExtensionByteBuf** rawMerge) -> ::MongoExtensionStatus* {
                    auto wrappedCtx = std::make_unique<host::QueryExecutionContext>(expCtx);
                    QueryExecutionContextAdapter execCtxAdapter(std::move(wrappedCtx), capability);
                    return dplCallback(dplCallbackUserData, &execCtxAdapter, rawSort, rawMerge);
                };
            }
            std::function<void()> deleter;
            if (dplCallbackDestroy) {
                deleter = [dplCallbackDestroy, dplCallbackUserData]() {
                    dplCallbackDestroy(dplCallbackUserData);
                };
            }
            host::DPLCallbackOwner dplOwner(std::move(invoker), capability, std::move(deleter));

            // The DocumentResultsAndMetadataAstNode constructor takes its own owned copy, so the
            // view here does not need to be owned.
            BSONObj specObj = bsonObjFromByteView(bsonSpec);

            uassertWellFormedStageSpec(
                specObj,
                DocumentSourceInternalDocumentResultsAndMetadata::kStageName,
                12601501,
                "create_document_results_and_metadata requires a well-formed "
                "$_internalDocumentResultsAndMetadata stage");

            *node =
                static_cast<::MongoExtensionAggStageAstNode*>(new host::HostAggStageAstNodeAdapter(
                    std::make_unique<host::DocumentResultsAndMetadataAstNode>(std::move(specObj),
                                                                              std::move(dplOwner)),
                    capability));
        },
        capability);
}
::MongoExtensionStatus* detail::markIdleThreadBlock(
    ::MongoExtensionIdleThreadBlock** idleThreadBlock,
    const char* location,
    const CapabilityVersion& capability) {
    return wrapCXXAndConvertExceptionToStatus(
        [&]() { *idleThreadBlock = new IdleThreadBlockAdapter(location, capability); }, capability);
}
}  // namespace mongo::extension::host_connector
