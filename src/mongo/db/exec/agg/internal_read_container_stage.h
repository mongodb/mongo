// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/document_source_internal_read_container_gen.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/util/modules.h"

#include <deque>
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
 * Each output document has the form {k: <Key>, v: <BinData>}, the same field names container oplog
 * entries use. The key type follows the container's key format: BinData for the string-keyed
 * container (its keys are raw bytes, such as a UUID) and NumberLong for the integer-keyed
 * container. Rows are emitted in cursor order.
 *
 * All rows are read into a queue on the first getNext(), then returned one at a time. Users must
 * ensure their container contents can fit safely in memory. Internal clients, such as an initial
 * sync cloner, use this stage to copy a container verbatim.
 */
class InternalReadContainerStage final : public Stage {
public:
    InternalReadContainerStage(std::string_view stageName,
                               const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
                               DocumentSourceInternalReadContainerSpec spec);

private:
    GetNextResult doGetNext() final;

    const DocumentSourceInternalReadContainerSpec _spec;

    // Validates the ident and reads every row of the container into '_docs'.
    void _loadDocs();

    // Rows not yet returned. `boost::none` until lazily populated by the first `doGetNext()`.
    boost::optional<std::deque<Document>> _docs;
};
}  // namespace mongo::exec::agg
