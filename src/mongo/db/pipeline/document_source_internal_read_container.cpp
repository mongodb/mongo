// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_internal_read_container.h"

#include "mongo/bson/bsontypes.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/version_context.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <string_view>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

using boost::intrusive_ptr;

DocumentSourceInternalReadContainer::DocumentSourceInternalReadContainer(
    const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
    DocumentSourceInternalReadContainerSpec spec)
    : DocumentSource(kStageName, pExpCtx), _spec(std::move(spec)) {}

// REGISTER_LITE_PARSED_DOCUMENT_SOURCE_WITH_FEATURE_FLAG would force AllowedWithClientType::kAny,
// so use the general macro to keep this stage internal-only while gating it on the feature flag.
REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(_internalReadContainer,
                                                   InternalReadContainerLiteParsed::parse,
                                                   AllowedWithApiStrict::kInternal,
                                                   AllowedWithClientType::kInternal,
                                                   &gFeatureFlagReplicatedFastCount,
                                                   true);

REGISTER_DOCUMENT_SOURCE_WITH_STAGE_PARAMS_DEFAULT(_internalReadContainer,
                                                   DocumentSourceInternalReadContainer,
                                                   InternalReadContainerStageParams);

ALLOCATE_DOCUMENT_SOURCE_ID(_internalReadContainer, DocumentSourceInternalReadContainer::id);

void InternalReadContainerLiteParsed::validate(const OperationContext* opCtx) const {
    uassert(ErrorCodes::IllegalOperation,
            str::stream() << DocumentSourceInternalReadContainer::kStageName
                          << " must be run directly against a mongod and cannot be run on a router",
            !opCtx->getService()->role().has(ClusterRole::RouterServer));

    // Stage registration only checks that the flag can be enabled, not that the current FCV
    // enables it, so check the FCV here.
    // TODO(SERVER-117326): Remove feature flag check.
    uassert(ErrorCodes::QueryFeatureNotAllowed,
            str::stream() << DocumentSourceInternalReadContainer::kStageName
                          << " requires featureFlagReplicatedFastCount to be enabled",
            gFeatureFlagReplicatedFastCount.isEnabledUseLatestFCVWhenUninitialized(
                VersionContext::getDecoration(opCtx),
                serverGlobalParams.featureCompatibility.acquireFCVSnapshot()));
}

intrusive_ptr<DocumentSource> DocumentSourceInternalReadContainer::createFromBson(
    BSONElement elem, const intrusive_ptr<ExpressionContext>& pExpCtx) {
    const NamespaceString& nss = pExpCtx->getNamespaceString();
    uassert(13957302,
            str::stream() << "The " << kStageName
                          << " stage must be run as a collectionless aggregate ({aggregate: 1}) "
                             "against the 'admin' database",
            nss.isAdminDB() && nss.isCollectionlessAggregateNS());

    uassert(13957301,
            str::stream() << DocumentSourceInternalReadContainer::kStageName
                          << " must take an object but found: " << typeName(elem.type()),
            elem.type() == BSONType::object);

    auto spec = DocumentSourceInternalReadContainerSpec::parse(
        elem.embeddedObject(), IDLParserContext(DocumentSourceInternalReadContainer::kStageName));

    uassert(ErrorCodes::NotImplemented,
            str::stream() << "Cannot scan container: '" << spec.getIdent()
                          << "' is not supported, only the replicated fast count containers can be "
                             "scanned",
            ident::isReplicatedFastCountIdent(spec.getIdent()));

    return make_intrusive<DocumentSourceInternalReadContainer>(pExpCtx, std::move(spec));
}

std::string_view DocumentSourceInternalReadContainer::getSourceName() const {
    return kStageName;
}

Value DocumentSourceInternalReadContainer::serialize(
    const query_shape::SerializationOptions& opts) const {
    return Value(Document{{kStageName, _spec.toBSON()}});
}

}  // namespace mongo
