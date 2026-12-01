// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/end_of_transaction_backfill_rebuild.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.coll");

// If the rebuilt namespace or shard is gone, the nested aggregate returns an empty, already-closed
// result (cursor id 0, no resume token, no status) that the getMore treats as a closed cursor.
TEST(EndOfTransactionBackfillRebuildTest,
     ParseChangeStreamRebuildResponseAcceptsEmptyResultWithoutCommandStatus) {
    const BSONObj emptyResult =
        fromjson("{cursor: {id: NumberLong(0), ns: \"test.coll\", firstBatch: []}}");

    auto response = parseChangeStreamRebuildResponse(kNss, emptyResult);
    ASSERT_EQ(CursorId(0), response.getCursorId());
    ASSERT_FALSE(response.getPostBatchResumeToken().has_value());
    ASSERT_TRUE(response.getBatch().empty());
}

// A normal rebuild reply carries the command status and is parsed as usual.
TEST(EndOfTransactionBackfillRebuildTest, ParseChangeStreamRebuildResponseParsesNormalResult) {
    const BSONObj okResult =
        fromjson("{ok: 1, cursor: {id: NumberLong(0), ns: \"test.coll\", firstBatch: []}}");

    auto response = parseChangeStreamRebuildResponse(kNss, okResult);
    ASSERT_EQ(CursorId(0), response.getCursorId());
}

}  // namespace
}  // namespace mongo
