// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/oplog_buffer.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/duration.h"
#include "mongo/util/interruptible.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace repl {
// This is a simple random-access "oplog buffer" based on a vector.
class OplogBufferMock : public RandomAccessOplogBuffer {
public:
    OplogBufferMock() : RandomAccessOplogBuffer() {};

    void startup(OperationContext* opCtx) final;
    void shutdown(OperationContext* opCtx) final;
    void push(OperationContext* opCtx,
              Batch::const_iterator begin,
              Batch::const_iterator end,
              boost::optional<const Cost&> cost = boost::none) final;
    void waitForSpace(OperationContext* opCtx, const Cost& cost) final {};
    bool isEmpty() const final;
    std::size_t getSize() const final;
    std::size_t getCount() const final;
    void clear(OperationContext* opCtx) final;
    bool tryPop(OperationContext* opCtx, Value* value) final;
    bool waitForDataFor(Milliseconds waitDuration, Interruptible* interruptible) final;
    bool waitForDataUntil(Date_t deadline, Interruptible* interruptible) final;
    bool peek(OperationContext* opCtx, Value* value) final;
    boost::optional<Value> lastObjectPushed(OperationContext* opCtx) const final;
    StatusWith<Value> findByTimestamp(OperationContext* opCtx, const Timestamp& ts) final;
    Status seekToTimestamp(OperationContext* opCtx,
                           const Timestamp& ts,
                           SeekStrategy exact = SeekStrategy::kExact) final;

private:
    mutable std::mutex _mutex;
    stdx::condition_variable _notEmptyCv;
    bool _hasShutDown = false;
    bool _hasStartedUp = false;
    std::vector<Value> _data;
    std::size_t _curIndex = 0;

    void clear(WithLock);
};


// Convenience routines for creating oplog entries to test with.
OplogEntry makeInsertOplogEntry(int t,
                                const NamespaceString& nss,
                                boost::optional<UUID> uuid = boost::none,
                                std::int64_t version = repl::OplogEntry::kOplogVersion);

OplogEntry makeDBCheckBatchEntry(int t,
                                 const NamespaceString& nss,
                                 boost::optional<UUID> uuid = boost::none);

OplogEntry makeNewPrimaryBatchEntry(
    int t, const boost::optional<RecordIdsGroupMembership>& recordIdsGroup = boost::none);

OplogEntry makeApplyOpsOplogEntry(int t,
                                  bool prepare,
                                  const std::vector<OplogEntry>& innerOps = {});

OplogEntry makeCommitTransactionOplogEntry(int t,
                                           const DatabaseName& dbName,
                                           bool prepared,
                                           boost::optional<int> count = boost::none);

OplogEntry makeAbortTransactionOplogEntry(int t, const DatabaseName& dbName);

std::vector<OplogEntry> makeMultiEntryTransactionOplogEntries(int t,
                                                              const DatabaseName& dbName,
                                                              bool prepared,
                                                              int count);

OplogEntry makeTruncateRangeEntry(int t, const NamespaceString& nss, const RecordId& maxRecordId);

OplogEntry makeTruncateRangeOnPreImagesEntry(int t, int maxTruncateTimestamp);

OplogEntry makeTruncateRangeOnOplogEntry(int t, int maxTruncateTimestamp);

std::string toString(const std::vector<OplogEntry>& ops);
}  // namespace repl
}  // namespace mongo
