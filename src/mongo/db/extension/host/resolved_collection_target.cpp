// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/host/resolved_collection_target.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/query/search/search_index_process_interface.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

namespace mongo::extension::host {

host_connector::ResolvedCollectionTarget resolveCollectionTarget(OperationContext* opCtx,
                                                                 const NamespaceString& nss,
                                                                 bool failOnTsColl,
                                                                 std::string_view errorContext) {
    host_connector::ResolvedCollectionTarget target{.nss = nss};
    // Nothing to resolve if the namespace names no collection.
    if (nss.coll().empty() || nss.isCollectionlessAggregateNS()) {
        return target;
    }
    try {
        // TODO SPM-4543: This uses the lookup that the built-in search index commands use, which is
        // registered for the shard and router services. Move it out of the search code before those
        // commands are removed.
        auto [uuid, view] =
            SearchIndexProcessInterface::get(opCtx)->fetchCollectionUUIDAndResolveView(
                opCtx, nss, failOnTsColl);
        target.uuid = std::move(uuid);
        target.view = std::move(view);
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>&) {
        // A router throws this when the target's database doesn't exist, whereas a shard returns no
        // UUID. Treat both as a missing target, which the caller decides how to handle.
    } catch (DBException& ex) {
        ex.addContext(str::stream() << "Failed to resolve the target namespace "
                                    << nss.toStringForErrorMsg() << errorContext);
        throw;
    }
    return target;
}

}  // namespace mongo::extension::host
