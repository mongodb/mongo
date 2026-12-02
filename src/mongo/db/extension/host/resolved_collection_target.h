// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/util/modules.h"

#include <string_view>

namespace mongo::extension::host {

/**
 * Resolves 'nss' to the UUID and view metadata of the collection it names, where a view resolves to
 * its source collection's UUID and the view's pipeline. The target's namespace is 'nss'.
 *
 * A target that does not exist, or a namespace that names no collection, resolves to a target with
 * no UUID rather than an error, since the caller decides what a missing target means. Any other
 * failure, e.g. a time-series target when 'failOnTsColl' is set, is rethrown with 'errorContext'
 * appended when it is non-empty.
 */
host_connector::ResolvedCollectionTarget resolveCollectionTarget(OperationContext* opCtx,
                                                                 const NamespaceString& nss,
                                                                 bool failOnTsColl,
                                                                 std::string_view errorContext);

}  // namespace mongo::extension::host
