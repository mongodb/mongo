// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/internal_read_container_stage.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/pipeline/document_source_internal_read_container.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <string_view>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

boost::intrusive_ptr<exec::agg::Stage> documentSourceInternalReadContainerToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* internalReadContainerDS =
        dynamic_cast<DocumentSourceInternalReadContainer*>(documentSource.get());

    tassert(
        13957303, "expected 'DocumentSourceInternalReadContainer' type", internalReadContainerDS);

    return make_intrusive<exec::agg::InternalReadContainerStage>(
        DocumentSourceInternalReadContainer::kStageName,
        internalReadContainerDS->getExpCtx(),
        internalReadContainerDS->getSpec());
}

namespace exec::agg {

void checkIdentExists(OperationContext* opCtx, const std::string_view ident) {
    // TODO SERVER-139578: Modify locking to account for the container scan.
    Lock::GlobalLock globalLock(opCtx, MODE_IS);

    // Nodes without local storage (e.g. a router) have no storage engine.
    auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
    uassert(ErrorCodes::IllegalOperation,
            str::stream() << "Cannot scan container: '" << ident
                          << "' because this node has no storage engine",
            storageEngine);

    auto* engine = storageEngine->getEngine();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);

    uassert(ErrorCodes::NamespaceNotFound,
            str::stream() << "Cannot scan container: ident '" << ident << "' does not exist",
            engine->hasIdent(ru, ident));
}

REGISTER_AGG_STAGE_MAPPING(_internalReadContainer,
                           DocumentSourceInternalReadContainer::id,
                           documentSourceInternalReadContainerToStageFn)

InternalReadContainerStage::InternalReadContainerStage(
    std::string_view stageName,
    const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
    DocumentSourceInternalReadContainerSpec spec)
    : Stage(stageName, pExpCtx), _spec(std::move(spec)) {}

GetNextResult InternalReadContainerStage::doGetNext() {
    if (!_identValidated) {
        const std::string_view ident = _spec.getIdent();
        checkIdentExists(pExpCtx->getOperationContext(), ident);
        _identValidated = true;
    }
    // TODO SERVER-139578: Implement container scanning.
    return GetNextResult::makeEOF();
}

}  // namespace exec::agg
}  // namespace mongo
