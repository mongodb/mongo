// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/single_doc_lookup/aggregation_single_document_lookup_executor.h"

#include "mongo/db/exec/single_doc_lookup/collection_acquirer.h"
#include "mongo/db/pipeline/process_interface/mongo_process_interface.h"
#include "mongo/s/commands/document_shard_key_query_conversion.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/timer.h"

namespace mongo::exec::agg {

SingleDocumentLookupExecutor::LookupResult AggregationSingleDocumentLookupExecutor::performLookup(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const SingleDocumentLookupTarget& target,
    const Document& documentKey,
    boost::optional<Timestamp> afterClusterTime) {
    // Time UUID resolution and the lookup itself. A lookup throw (e.g. TooManyMatchingDocuments)
    // records nothing: the outcome is neither found nor not-found, and the timer simply unwinds.
    Timer timer;

    auto* opCtx = expCtx->getOperationContext();
    const auto collectionUUID = target.expectedUUID();

    // Build the readConcern only here, on the routed path that actually consumes it.
    // 'afterClusterTime' makes the remote read return a majority snapshot at or after the event's
    // clusterTime.
    boost::optional<BSONObj> readConcern;
    if (afterClusterTime) {
        readConcern = BSON("level" << "majority"
                                   << "afterClusterTime" << *afterClusterTime);
    }

    // Only pay for the Document <-> BSONObj round trip when the document key actually contains
    // dollar-prefixed field names or values that would otherwise be misread as query operators.
    boost::optional<Document> escapedKey;
    if (containsDollarPrefixedFieldNamesOnTopLevel(documentKey)) {
        escapedKey = Document{convertDocumentIntoQuery(documentKey.toBson())};
    }

    // In case the lookup target is UUID, we need to resolve the real target nss by acquiring the
    // collection given the DatabaseName and UUID.
    boost::optional<NamespaceString> resolvedNss = [&]() -> boost::optional<NamespaceString> {
        if (!target.isUUIDKeyed()) {
            return target.nss();
        }

        try {
            OnDemandCollectionAcquirer acquirer;
            auto resolvedAcquisition = acquirer.acquireCollection(opCtx, target);
            if (!resolvedAcquisition.exists()) {
                return boost::none;
            }
            return resolvedAcquisition.nss();
        } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>&) {
            return boost::none;
        }
    }();

    if (!resolvedNss) {
        _recorder.recordNotFound(timer.elapsed());
        return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
    }

    auto result =
        expCtx->getMongoProcessInterface()->lookupSingleDocument(expCtx,
                                                                 *resolvedNss,
                                                                 collectionUUID,
                                                                 escapedKey.value_or(documentKey),
                                                                 std::move(readConcern));

    if (result) {
        _recorder.recordFound(timer.elapsed());
        return {LookupResult::HandledStatus::kDocumentFound, std::move(*result)};
    }
    _recorder.recordNotFound(timer.elapsed());
    return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
}

}  // namespace mongo::exec::agg
