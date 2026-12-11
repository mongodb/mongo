// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/data_range.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/replicated_fast_count/collection_hash.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/util/modules.h"

#include <cstdint>

namespace mongo {
namespace repl {

/**
 * Computes a per-document hash to be stored on the oplog entry for continuous internode
 * validation.
 *
 * Public so that offline validation can compute the same hash over a collection's documents.
 */
[[MONGO_MOD_PUBLIC]] CollectionHash computeDocValidationHash(const BSONObj& doc);

/**
 * Computes the same hash over a document that is already held as a range of bytes.
 */
[[MONGO_MOD_PUBLIC]] CollectionHash computeDocValidationHash(ConstDataRange doc);

/**
 * Computes the validation hash for an update. The pre-image and post-image are hashed independently
 * and XOR-ed together so the value composes with the delta-based collection validation hash:
 * XOR-ing removes the pre-image's contribution and adds the post-image's.
 */
CollectionHash computeUpdateValidationHash(const BSONObj& preImage, const BSONObj& postImage);

/**
 * Returns true if continuous internode validation per document is enabled for the given
 * OperationContext. This indicates whether per-document validation hashes should be computed
 * and stored on the oplog entries.
 */
bool isContinuousInternodeValidationPerDocumentEnabled(OperationContext* opCtx);

/**
 * Returns true if continuous internode validation per collection is enabled for the given
 * OperationContext.
 */
bool isContinuousInternodeValidationPerCollectionEnabled(OperationContext* opCtx);

/**
 * Returns true if 'coll' has reproducible record IDs and belongs to a namespace whose writes are
 * eligible to carry per-document validation hashes for its collection hash.
 */
[[MONGO_MOD_PUBLIC]] bool isCollectionHashEligible(const CollectionPtr& coll);

/**
 * Returns true if the storage engine has a startup recovery checkpoint timestamp
 * and its latest stable recovery checkpoint timestamp has not yet advanced past it.
 */
[[MONGO_MOD_PUBLIC]] bool isOnFirstStorageCheckpoint(OperationContext* opCtx);
}  // namespace repl
}  // namespace mongo
