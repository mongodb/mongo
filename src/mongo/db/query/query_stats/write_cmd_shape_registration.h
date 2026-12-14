// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/feature_flag.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/query/query_shape/delete_cmd_shape.h"
#include "mongo/db/query/query_shape/query_shape.h"
#include "mongo/db/query/query_shape/update_cmd_shape.h"
#include "mongo/db/query/query_stats/write_key.h"
#include "mongo/db/query/write_ops/delete_request_gen.h"
#include "mongo/db/query/write_ops/parsed_delete.h"
#include "mongo/db/query/write_ops/parsed_update.h"
#include "mongo/db/query/write_ops/update_request.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/shard_role/shard_catalog/collection_type.h"

#include <concepts>
#include <functional>
#include <variant>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::query_stats {

template <typename Request>
concept WriteCommandRequest = requires(const Request& r) {
    { r.getWriteCommandRequestBase() } -> std::same_as<const write_ops::WriteCommandRequestBase&>;
};

template <typename T>
concept WriteCmdTypes = requires {
    typename T::CmdShape;
    typename T::Key;
    typename T::Request;
    typename T::ParsedRequest;
    { T::featureFlag } -> std::convertible_to<const FCVGatedFeatureFlag*>;
    requires WriteCommandRequest<typename T::Request>;
};

struct UpdateTypes {
    using CmdShape = query_shape::UpdateCmdShape;
    using Key = query_stats::UpdateKey;
    using Request = write_ops::UpdateCommandRequest;
    using ParsedRequest = ParsedUpdate;
    static const FCVGatedFeatureFlag* const featureFlag;
};

struct DeleteTypes {
    using CmdShape = query_shape::DeleteCmdShape;
    using Key = query_stats::DeleteKey;
    using Request = write_ops::DeleteCommandRequest;
    using ParsedRequest = ParsedDelete;
    static const FCVGatedFeatureFlag* const featureFlag;
};

/**
 * Computes the query shape of an update or delete command and records its hash in CurOp (for slow
 * query logs)
 *
 * Returns a DeferredQueryShape for the command, or boost::none if query stats collection is
 * unsupported for this command (e.g. the feature flag is disabled, or encrypted fields are
 * present).
 */
template <WriteCmdTypes T>
boost::optional<query_shape::DeferredQueryShape> computeAndStoreQueryShapeHash(
    OperationContext* opCtx,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const typename T::Request& wholeOp,
    const typename T::ParsedRequest& parsedRequest);

/**
 * Computes the query shape of an update or delete command, records its hash in CurOp (for slow
 * query logs), and registers it with the query stats store.
 *
 * Skips computing the shape if query stats collection is unsupported for this command (e.g. the
 * feature flag is disabled, or encrypted fields are present).
 */
template <WriteCmdTypes T>
void computeShapeAndRegisterQueryStats(OperationContext* opCtx,
                                       const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                       const typename T::Request& wholeOp,
                                       const typename T::ParsedRequest& parsedRequest,
                                       query_shape::CollectionType collType);

/**
 * Computes the query shape of an insert command, records its hash in CurOp (for slow query logs),
 * and registers it with the query stats store.
 *
 * Skips computing the shape if query stats collection is unsupported for this command (ex feature
 * flag disabled, or encrypted fields present).
 */
void computeInsertShapeAndRegisterQueryStats(OperationContext* opCtx,
                                             const write_ops::InsertCommandRequest& wholeOp,
                                             query_shape::CollectionType collType);

/**
 * Registers the update op at 'opIdx' of a bulkWrite command with the query stats store. The shape
 * is built only if the op is sampled.
 *
 * TODO SERVER-134827: Compute the op's query shape hash and record it in CurOp.
 *
 * Skips registration if query stats collection is unsupported for this op.
 */
void registerBulkWriteUpdateOpQueryStats(OperationContext* opCtx,
                                         const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                         const BulkWriteCommandRequest& request,
                                         size_t opIdx,
                                         const ParsedUpdate& parsedUpdate,
                                         query_shape::CollectionType collType);

/**
 * Same as registerBulkWriteUpdateOpQueryStats(), for the delete op at 'opIdx'.
 */
void registerBulkWriteDeleteOpQueryStats(OperationContext* opCtx,
                                         const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                         const BulkWriteCommandRequest& request,
                                         size_t opIdx,
                                         const ParsedDelete& parsedDelete,
                                         query_shape::CollectionType collType);

/**
 * Registers a group of consecutive insert ops of a bulkWrite command on 'nss', starting at
 * 'firstOpIdx', as a single execution. All inserts in a group share one query stats key.
 * 'firstOpIdx' must be an insert op on 'nss'.
 */
void registerBulkWriteInsertGroupQueryStats(OperationContext* opCtx,
                                            const BulkWriteCommandRequest& request,
                                            size_t firstOpIdx,
                                            const NamespaceString& nss,
                                            query_shape::CollectionType collType);

/**
 * The parsed findAndModify write whose shape is being computed: either the update branch or the
 * remove branch. Like 'ParsedFindAndModify', which stores the same two alternatives, the branch is
 * modeled as a variant so the shape computation is written once. The references are borrowed: they
 * must outlive the shape built from them.
 */
using FindAndModifyParsedWrite = std::variant<std::reference_wrapper<const ParsedUpdate>,
                                              std::reference_wrapper<const ParsedDelete>>;

/**
 * Computes the findAndModify shape and records its query shape hash in CurOp without registering
 * it with the query stats store. Used by explain, which reports the hash but must not create a
 * query stats entry.
 *
 * Skips computing the shape if query stats collection is unsupported for this command (e.g. the
 * feature flag is disabled, or encrypted fields are present).
 */
void computeFindAndModifyShapeAndStoreHash(OperationContext* opCtx,
                                           const write_ops::FindAndModifyCommandRequest& wholeOp,
                                           const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                           const FindAndModifyParsedWrite& parsed);

/**
 * Computes the query shape of a findAndModify command, records its hash in CurOp (for slow query
 * logs), and registers it with the query stats store.
 *
 * findAndModify has no WriteCommandRequestBase, so it cannot use the WriteCmdTypes template; like
 * insert, it gets its own entry point.
 *
 * Skips computing the shape if query stats collection is unsupported for this command (e.g. the
 * feature flag is disabled, or encrypted fields are present).
 */
void computeFindAndModifyShapeAndRegisterQueryStats(
    OperationContext* opCtx,
    const write_ops::FindAndModifyCommandRequest& wholeOp,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const FindAndModifyParsedWrite& parsed,
    query_shape::CollectionType collType);

/**
 * Builds the findAndModify query shape from the parsed write and records its hash in CurOp, like
 * the registration entry point above, but does not register it with the query stats store.
 *
 * The returned deferred shape borrows the parsed write in 'parsed' and the request it references.
 * They must remain alive until the deferred shape is destroyed; some paths (for example the
 * simple _id fast path or internal-client exclusions) can return without forcing the shape.
 *
 * Returns boost::none when query stats collection is unsupported for this command (ex feature
 * flag disabled, or encrypted fields present).
 */
boost::optional<query_shape::DeferredQueryShape> makeFindAndModifyShapeAndStoreHash(
    OperationContext* opCtx,
    const write_ops::FindAndModifyCommandRequest& wholeOp,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const FindAndModifyParsedWrite& parsed);

}  // namespace mongo::query_stats
