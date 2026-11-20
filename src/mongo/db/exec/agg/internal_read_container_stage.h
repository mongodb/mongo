// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/pipeline/document_source_internal_read_container_gen.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/util/modules.h"

#include <string_view>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {
/**
 * Internal-only stage that scans every entry of a storage engine container, identified by its
 * ident, and emits one document per entry.
 *
 *   {$_internalReadContainer: {ident: "<ident>"}}
 *
 * Each output document has the form {key: <Key>, value: <BinData>}. The key type follows the
 * container's key format, which is read from the storage engine. Containers are either
 * integer-keyed or string-keyed.
 *
 * Internal clients, such as an initial sync cloner, use this stage to copy a container verbatim.
 */
class InternalReadContainerStage final : public Stage {
public:
    InternalReadContainerStage(std::string_view stageName,
                               const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
                               DocumentSourceInternalReadContainerSpec spec);

private:
    GetNextResult doGetNext() final;

    const DocumentSourceInternalReadContainerSpec _spec;

    // The ident existence in the storage engine is confirmed.
    // TODO SERVER-139578: Adjust description once scanning is implemented.
    bool _identValidated = false;
};
}  // namespace mongo::exec::agg
