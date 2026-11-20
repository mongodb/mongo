// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/crypto/fle_field_schema_gen.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"
#include "mongo/db/query/write_ops/single_write_result_gen.h"
#include "mongo/db/query/write_ops/update_result.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/query/write_ops/write_ops_exec_util.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/query/write_ops/write_ops_parsers.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/shard_role/shard_catalog/collection_operation_source.h"
#include "mongo/db/shard_role/shard_catalog/collection_type.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/versioning_protocol/stale_exception.h"
#include "mongo/executor/task_executor.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <cstddef>
#include <memory>
#include <vector>

#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

class CanonicalQuery;
class CurOp;
class DeleteRequest;
class ExpressionContext;
class OpDebug;
class PlanExecutor;
class UpdateRequest;

struct ParsedDelete;
struct ParsedUpdate;

// TODO SERVER-107768: Remove the forward declaration here.
namespace timeseries {
class CollectionPreConditions;
}  // namespace timeseries

namespace write_ops_exec {

/**
 * Observer notified after a write request has been parsed but before it is canonicalized.
 *
 * The parsed (pre-canonicalization) state reflects the query as it was written, and is the state
 * query shapes must be computed from: canonicalization may optimize it. The collection type of the
 * collection the write is executed against is passed along for query stats keys.
 *
 * Callers that do not need the parsed state pass no observer, which is the default.
 */
class ParsedWriteObserver {
public:
    virtual ~ParsedWriteObserver() = default;

    virtual void onParsedUpdate(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                const ParsedUpdate& parsedUpdate,
                                query_shape::CollectionType collectionType) {}

    virtual void onParsedDelete(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                const ParsedDelete& parsedDelete,
                                query_shape::CollectionType collectionType) {}
};

/**
 * The result of performing a single write, possibly within a batch.
 */
struct [[MONGO_MOD_PUBLIC]] WriteResult {
    /**
     * Maps 1-to-1 to single ops in request. May be shorter than input if there are errors.
     */
    std::vector<StatusWith<SingleWriteResult>> results;

    // Stores the statement ids for the ops that had already been executed, thus were not executed
    // by this write.
    std::vector<StmtId> retriedStmtIds;

    // In case of an error, whether the operation can continue.
    bool canContinue = true;
};

/**
 * Returns true if the batch can continue, false to stop the batch, or throws to fail the command.
 */
bool handleError(OperationContext* opCtx,
                 const DBException& ex,
                 const NamespaceString& nss,
                 bool ordered,
                 bool isMultiUpdate,
                 boost::optional<UUID> sampleId,
                 WriteResult* out);

bool getFleCrudProcessed(const boost::optional<EncryptionInformation>& encryptionInfo);

/**
 * Returns true if caller should try to insert more documents. Does nothing else if batch is empty.
 */
bool insertBatchAndHandleErrors(OperationContext* opCtx,
                                const NamespaceString& nss,
                                const timeseries::CollectionPreConditions& preConditions,
                                bool ordered,
                                std::vector<InsertStatement>& batch,
                                OperationSource source,
                                LastOpFixer* lastOpFixer,
                                WriteResult* out);

/**
 * Collect query stats metrics on mongod.
 */
void collectQueryStats(OperationContext* opCtx, CurOp& curOp);

/**
 * Executes an update, supports returning a pre/post image. The returned document is placed into
 * docFound (if applicable). Should be called in a writeConflictRetry loop.
 */
UpdateResult performUpdate(OperationContext* opCtx,
                           const NamespaceString& nss,
                           CurOp* curOp,
                           bool inTransaction,
                           bool remove,
                           bool upsert,
                           boost::optional<BSONObj>& docFound,
                           UpdateRequest* updateRequest,
                           const timeseries::CollectionPreConditions& preConditions,
                           bool isTimeseriesLogicalRequest,
                           ParsedWriteObserver* observer = nullptr);

/**
 * Executes a delete, supports returning the deleted document. the returned document is placed into
 * docFound (if applicable). Should be called in a writeConflictRetry loop. Returns the number of
 * documents deleted as a long long to conform to OpDebug interface.
 */
long long performDelete(OperationContext* opCtx,
                        const NamespaceString& nss,
                        DeleteRequest* deleteRequest,
                        CurOp* curOp,
                        bool inTransaction,
                        boost::optional<BSONObj>& docFound,
                        const timeseries::CollectionPreConditions& preConditions,
                        bool isTimeseriesLogicalRequest = false,
                        ParsedWriteObserver* observer = nullptr);

/**
 * Generates a WriteError for a given Status.
 * TODO SERVER-115819 remove external dependencies on this function.
 */
[[MONGO_MOD_NEEDS_REPLACEMENT]] boost::optional<write_ops::WriteError> generateError(
    OperationContext* opCtx, const Status& status, int index, size_t numErrors);

/**
 * Updates the retryable write stats if the write op contains retry.
 */
void updateRetryStats(OperationContext* opCtx, bool containsRetry);

/**
 * Marks the op as complete, log it and profile if appropriate.
 */
void logOperationAndProfileIfNeeded(OperationContext* opCtx, CurOp* curOp);

/**
 * Performs a batch of inserts, updates, or deletes.
 *
 * These functions handle all of the work of doing the writes, including locking, incrementing
 * counters, managing CurOp, and of course actually doing the write. Waiting for the writeConcern is
 * *not* handled by these functions and is expected to be done by the caller if needed.
 *
 * NotPrimaryErrorTracker is updated for failures of individual writes, but not for batch errors
 * reported by an exception being thrown from these functions. Callers are responsible for managing
 * NotPrimaryErrorTracker in that case. This should generally be combined with
 * NotPrimaryErrorTracker handling from parse failures.
 *
 * 'type' indicates whether the operation was induced by a standard write, a chunk migration, or a
 * time-series insert.
 *
 * Note: performInserts() gets called for both user and internal (like initial sync oplog buffer)
 * inserts.
 *
 * Note: these functions do not by themselves handle any logic dealing with recognizing whether an
 * operation is a logical time-series operation or not. This has to be handled at the layer above
 * it, and passed in through the CollectionPreConditions parameter. If the CollectionPreCondition
 * object is not passed in, a CollectionPreCondition object will still be constructed, but it will
 * be assumed that we are not performing a logical time-series operation.
 */
[[MONGO_MOD_PUBLIC]] WriteResult performInserts(
    OperationContext* opCtx,
    const write_ops::InsertCommandRequest& op,
    boost::optional<const timeseries::CollectionPreConditions&> preConditions = boost::none,
    OperationSource source = OperationSource::kStandard);
[[MONGO_MOD_PUBLIC]] WriteResult performUpdates(
    OperationContext* opCtx,
    const write_ops::UpdateCommandRequest& op,
    boost::optional<const timeseries::CollectionPreConditions&> preConditions = boost::none,
    OperationSource source = OperationSource::kStandard);
[[MONGO_MOD_PUBLIC]] WriteResult performDeletes(
    OperationContext* opCtx,
    const write_ops::DeleteCommandRequest& op,
    boost::optional<const timeseries::CollectionPreConditions&> preConditions = boost::none,
    OperationSource source = OperationSource::kStandard);

void runTimeseriesRetryableUpdates(OperationContext* opCtx,
                                   const NamespaceString& nss,
                                   const write_ops::UpdateCommandRequest& wholeOp,
                                   const timeseries::CollectionPreConditions& preConditions,
                                   std::shared_ptr<executor::TaskExecutor> executor,
                                   write_ops_exec::WriteResult* reply);

/**
 * Populate 'opDebug' with stats describing the execution of an update operation. Illegal to call
 * with a null OpDebug pointer.
 */
void recordUpdateResultInOpDebug(const UpdateResult& updateResult, OpDebug* opDebug);

/**
 * Returns true if an update failure due to a given DuplicateKey error is eligible for retry.
 */
bool shouldRetryDuplicateKeyException(OperationContext* opCtx,
                                      const UpdateRequest& updateRequest,
                                      const CanonicalQuery& cq,
                                      const DuplicateKeyErrorInfo& errorInfo,
                                      int retryAttempts);

/*
 * Populates 'result' with the explain information for the write requests.
 */
void explainUpdate(OperationContext* opCtx,
                   UpdateRequest& updateRequest,
                   const write_ops::UpdateCommandRequest* updateOp,
                   bool isTimeseriesViewRequest,
                   const SerializationContext& serializationContext,
                   const BSONObj& command,
                   const timeseries::CollectionPreConditions& preConditions,
                   ExplainOptions::Verbosity verbosity,
                   rpc::ReplyBuilderInterface* result);

void explainDelete(OperationContext* opCtx,
                   DeleteRequest& deleteRequest,
                   const write_ops::DeleteCommandRequest* deleteOp,
                   bool isTimeseriesViewRequest,
                   const SerializationContext& serializationContext,
                   const BSONObj& command,
                   const timeseries::CollectionPreConditions& preConditions,
                   ExplainOptions::Verbosity verbosity,
                   rpc::ReplyBuilderInterface* result);

}  // namespace write_ops_exec
}  // namespace mongo
