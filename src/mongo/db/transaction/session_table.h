// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/timestamp.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/modules.h"
#include "mongo/util/observable_mutex.h"
#include "mongo/util/tracking/allocator.h"
#include "mongo/util/tracking/context.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <scoped_allocator>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo {

/**
 * In-memory map from a session's lsid to its latest SessionTxnRecord.
 *
 * Records are immutable: an upsert replaces the entry's pointer. A reader that holds a Record keeps
 * a consistent copy after the entry is replaced or removed.
 *
 * The table is split into partitions, each guarded by its own mutex. The partition is chosen by a
 * hash of the lsid's 'id' component, which a parent session shares with its internal child
 * sessions, so a session family lives in one partition and so does its part of the parent index.
 * Point operations lock one partition; getOpenTransactions() and removeAllAtOrBefore() lock one
 * partition at a time.
 *
 * The number of partitions comes from the 'sessionTablePartitions' startup parameter, by the
 * catalog's rule (SessionCatalog::computeNumPartitions).
 */
class [[MONGO_MOD_PUBLIC]] SessionTable {
public:
    using Record = std::shared_ptr<const SessionTxnRecord>;

    SessionTable();

    SessionTable(const SessionTable&) = delete;
    SessionTable& operator=(const SessionTable&) = delete;

    /**
     * Estimated memory held by 'record', which its caller allocates: the record with its shared_ptr
     * control block, affectedNamespaces and sizeMetadata arrays and namespace strings. The table's
     * maps are counted by its allocator instead.
     */
    static int64_t estimateBytes(const SessionTxnRecord& record);

    /**
     * Installs `record` as its session's entry unless the entry holds a record with a later
     * lastWriteOpTime. A record with the same lastWriteOpTime replaces the entry. Returns
     * boost::none if `record` was installed, otherwise returns the `lastWriteOpTime` of the
     * resident entry.
     */
    boost::optional<repl::OpTime> upsert(Record record);

    /**
     * Returns the entry for 'lsid', or nullptr if there is none.
     */
    Record get(const LogicalSessionId& lsid) const;

    /**
     * Returns the entries whose parentLsid is 'parentLsid', in no particular order.
     */
    std::vector<Record> getChildren(const LogicalSessionId& parentLsid) const;

    /**
     * Returns the entries whose state is inProgress or prepared, in no particular order. Not a
     * consistent cut across partitions while other threads change the table.
     */
    std::vector<Record> getOpenTransactions() const;

    /**
     * Returns every entry, in no particular order. Locks one partition at a time, so callers that
     * need a consistent cut must prevent concurrent updates.
     */
    std::vector<Record> getAllRecords() const;

    /**
     * Removes the entry for 'lsid'. Returns whether there was one.
     */
    bool remove(const LogicalSessionId& lsid);

    /**
     * Removes the entry for 'lsid' only if its lastWriteOpTime is before 'opTime'. Returns whether
     * the entry was removed.
     */
    bool removeIfOlderThan(const LogicalSessionId& lsid, const repl::OpTime& opTime);

    /**
     * Removes every entry whose lastWriteOpTime has a timestamp at or before 'ts', except entries
     * whose state is inProgress or prepared. Only timestamps are compared; the term is ignored.
     * Walks one partition at a time, so an entry upserted into a partition already walked stays.
     * Returns the number of entries removed.
     */
    int64_t removeAllAtOrBefore(const Timestamp& ts);

    /**
     * Number of entries, and the memory the table holds: estimateBytes() of each entry's record
     * plus every byte its maps have allocated, counted by its allocator, including slot arrays they
     * keep after entries are removed. They are read without a lock and can lag operations that run
     * concurrently.
     */
    int64_t getNumEntries() const;
    int64_t getNumBytes() const;

    size_t numPartitions_forTest() const {
        return _numPartitions;
    }

    /**
     * Runs 'fn' while holding the partition that owns 'lsid'.
     */
    void withPartitionLocked_forTest(const LogicalSessionId& lsid,
                                     const std::function<void()>& fn) const;

private:
    template <class T>
    using Allocator = tracking::Allocator<T>;

    using LsidSet = stdx::unordered_set<LogicalSessionId,
                                        LogicalSessionIdHash,
                                        std::equal_to<LogicalSessionId>,
                                        Allocator<LogicalSessionId>>;

    // The scoped adaptor passes the allocator on to the sets the map constructs, so the sets in the
    // parent index are counted too.
    template <class V>
    using LsidMap = stdx::unordered_map<
        LogicalSessionId,
        V,
        LogicalSessionIdHash,
        std::equal_to<LogicalSessionId>,
        std::scoped_allocator_adaptor<Allocator<std::pair<const LogicalSessionId, V>>>>;

    struct Entry {
        Record record;
        int64_t bytes = 0;
    };

    // Aligned so that no two partitions share a cache line: ObservableMutex writes its counters on
    // every lock.
    struct alignas(std::hardware_destructive_interference_size) Partition {
        explicit Partition(tracking::Context& context)
            : entries(context.makeAllocator<std::pair<const LogicalSessionId, Entry>>()),
              children(context.makeAllocator<std::pair<const LogicalSessionId, LsidSet>>()),
              openTransactions(context.makeAllocator<LogicalSessionId>()) {}

        mutable ObservableMutex<std::mutex> mutex;
        LsidMap<Entry> entries;
        // parentLsid -> the lsids of the entries whose record has that parentLsid.
        LsidMap<LsidSet> children;
        // The lsids of the entries whose state is inProgress or prepared.
        LsidSet openTransactions;
        // Written under 'mutex', read without it. 'numBytes' covers the records only.
        Atomic<int64_t> numEntries{0};
        Atomic<int64_t> numBytes{0};
    };

    Partition& _partitionFor(const LogicalSessionId& lsid) const;

    // Takes the entry out of 'partition' and returns its record, for the caller to destroy after
    // unlocking the partition.
    static Record _erase(Partition& partition, LsidMap<Entry>::iterator it);

    // Adds 'record' to the parent index if it has a parentLsid, and to the open-transaction set if
    // its state is inProgress or prepared.
    static void _index(Partition& partition, const SessionTxnRecord& record);

    // Removes 'record' from whichever of the parent index and the open-transaction set hold it.
    static void _unindex(Partition& partition, const SessionTxnRecord& record);

    // Counts the bytes every partition's maps allocate. Declared first so it outlives them.
    tracking::Context _context;
    const size_t _numPartitions;
    // Each partition is built with '_context', so they are not a default-constructed array.
    std::vector<std::unique_ptr<Partition>> _partitions;
};

}  // namespace mongo
