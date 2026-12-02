// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/internal_read_container_stage.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/pipeline/document_source_internal_read_container.h"
#include "mongo/db/repl/container_oplog_entry_serialization.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <span>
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

namespace {
// The caller must hold the global lock.
void checkIdentExists(OperationContext* opCtx, const std::string_view ident) {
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

// The cursor's spans are views into storage engine memory that are only valid until the next
// cursor call, so copy them into an owned Document before advancing.
//
// The field names 'k' and 'v' intentionally mirror how container oplog entries identify a container
// key and value.
// TODO SERVER-139711: Consider utilizing IDL for parse and serialization support.
Document toDocument(const repl::ContainerKey& key, std::span<const char> value) {
    BSONObjBuilder builder;
    key.serialize("k", &builder);
    repl::ContainerVal(value).serialize("v", &builder);
    return Document{builder.obj()};
}

// Reads every remaining row of the cursor into owned Documents. The caller must hold the global
// lock for the duration of the call.
template <typename Cursor>
std::deque<Document> readAllRows(Cursor& cursor, ExpressionContext* expCtx) {
    std::deque<Document> docs;
    while (auto row = cursor.next()) {
        // The scan is unbounded and holds the global lock, so it must remain interruptible.
        expCtx->checkForInterrupt();
        docs.push_back(toDocument(repl::ContainerKey(row->first), row->second));
    }
    return docs;
}

// The fast count containers can exist on disk before the replicated fast count manager is bound to
// them, in which case the manager has no cursor to hand out.
// TODO SERVER-140285: handle unbounded stores gracefully rather than throw.
void uassertFastCountCursorAvailable(bool cursorAvailable, std::string_view ident) {
    uassert(ErrorCodes::NotYetInitialized,
            str::stream() << "Cannot scan container: ident '" << ident
                          << "' exists, but the replicated fast count manager has not been "
                             "initialized to track it yet",
            cursorAvailable);
}
}  // namespace

REGISTER_AGG_STAGE_MAPPING(_internalReadContainer,
                           DocumentSourceInternalReadContainer::id,
                           documentSourceInternalReadContainerToStageFn)

InternalReadContainerStage::InternalReadContainerStage(
    std::string_view stageName,
    const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
    DocumentSourceInternalReadContainerSpec spec)
    : Stage(stageName, pExpCtx), _spec(std::move(spec)) {}

void InternalReadContainerStage::_loadDocs() {
    auto* opCtx = pExpCtx->getOperationContext();
    const std::string_view ident = _spec.getIdent();

    // The cursors are only valid while the lock is held, so hold it across the whole scan.
    // TODO SERVER-139854: Re-evaluate reading all rows into memory.
    Lock::GlobalLock globalLock(opCtx, MODE_IS);
    checkIdentExists(opCtx, ident);

    auto& manager =
        replicated_fast_count::ReplicatedFastCountManager::get(opCtx->getServiceContext());

    // '_docs' is only assigned once the whole scan succeeds, so a failed load never leaves behind a
    // partial or empty queue.
    if (ident == ident::kFastCountMetadataStore) {
        auto cursor = manager.getSizeCountStoreCursor(opCtx);
        uassertFastCountCursorAvailable(cursor != nullptr, ident);
        _docs = readAllRows(*cursor, pExpCtx.get());
    } else {
        tassert(13957802,
                str::stream() << "unexpected container ident: " << ident,
                ident == ident::kFastCountMetadataStoreTimestamps);
        auto cursor = manager.getTimestampStoreCursor(opCtx);
        uassertFastCountCursorAvailable(cursor != nullptr, ident);
        _docs = readAllRows(*cursor, pExpCtx.get());
    }
}

GetNextResult InternalReadContainerStage::doGetNext() {
    if (!_docs) {
        _loadDocs();
    }

    if (_docs->empty()) {
        return GetNextResult::makeEOF();
    }

    Document doc = std::move(_docs->front());
    _docs->pop_front();
    return doc;
}

}  // namespace exec::agg
}  // namespace mongo
