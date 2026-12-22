// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_table.h"

#include "mongo/db/namespace_string.h"
#include "mongo/db/replicated_fast_count/durable_size_metadata_gen.h"
#include "mongo/db/session/session_catalog.h"
#include "mongo/db/transaction/session_table_gen.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/observable_mutex_registry.h"

#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

namespace mongo {
namespace {

bool isOpenTransaction(const SessionTxnRecord& record) {
    const auto& state = record.getState();
    return state == DurableTxnStateEnum::kInProgress || state == DurableTxnStateEnum::kPrepared;
}

/**
 * Locks a partition's mutex for its scope and records it as the one the calling thread holds, see
 * session_catalog_detail::heldTablePartition(). Debug builds fail if the thread already holds a
 * table partition, before locking, so locking the same one twice fails instead of deadlocking.
 */
class LockedPartition {
public:
    explicit LockedPartition(ObservableMutex<std::mutex>& mutex) : _mutex(mutex) {
        auto& held = session_catalog_detail::heldTablePartition();
        dassert(!held, "Locked a second session table partition");
        _mutex.lock();
        held = &_mutex;
    }

    ~LockedPartition() {
        session_catalog_detail::heldTablePartition() = nullptr;
        _mutex.unlock();
    }

    LockedPartition(const LockedPartition&) = delete;
    LockedPartition& operator=(const LockedPartition&) = delete;

private:
    ObservableMutex<std::mutex>& _mutex;
};

}  // namespace

SessionTable::SessionTable()
    : _numPartitions(SessionCatalog::computeNumPartitions(gSessionTablePartitions)) {
    _partitions.reserve(_numPartitions);
    for (size_t i = 0; i < _numPartitions; ++i) {
        _partitions.push_back(std::make_unique<Partition>(_context));
        const auto label = fmt::format("partition_{}", i);
        ObservableMutexRegistry::get().add(
            "sessionTableMutex", _partitions[i]->mutex, std::string_view{label});
    }
}

int64_t SessionTable::estimateBytes(const SessionTxnRecord& record) {
    // std::shared_ptr's internal bookkeeping, allocated on the heap with the record: the control
    // block's vtable pointer and its two reference counts.
    constexpr int64_t kControlBlockBytes = sizeof(void*) + 2 * sizeof(int32_t);
    int64_t bytes = sizeof(SessionTxnRecord) + kControlBlockBytes;
    if (const auto& namespaces = record.getAffectedNamespaces()) {
        bytes += namespaces->capacity() * sizeof(NamespaceString);
        for (const auto& nss : *namespaces) {
            bytes += nss.size();
        }
    }
    if (const auto& sizeMetadata = record.getSizeMetadata()) {
        bytes += sizeMetadata->capacity() * sizeof(MultiOpSizeMetadata);
    }
    return bytes;
}

SessionTable::Partition& SessionTable::_partitionFor(const LogicalSessionId& lsid) const {
    return *_partitions[SessionCatalog::computePartitionIndex(lsid, _numPartitions)];
}

void SessionTable::_index(Partition& partition, const SessionTxnRecord& record) {
    if (const auto& parentLsid = record.getParentSessionId()) {
        partition.children[*parentLsid].insert(record.getSessionId());
    }
    if (isOpenTransaction(record)) {
        partition.openTransactions.insert(record.getSessionId());
    }
}

void SessionTable::_unindex(Partition& partition, const SessionTxnRecord& record) {
    if (const auto& parentLsid = record.getParentSessionId()) {
        auto it = partition.children.find(*parentLsid);
        if (it != partition.children.end()) {
            it->second.erase(record.getSessionId());
            if (it->second.empty()) {
                partition.children.erase(it);
            }
        }
    }
    partition.openTransactions.erase(record.getSessionId());
}

SessionTable::Record SessionTable::_erase(Partition& partition, LsidMap<Entry>::iterator it) {
    auto record = std::move(it->second.record);
    partition.numEntries.fetchAndSubtractRelaxed(1);
    partition.numBytes.fetchAndSubtractRelaxed(it->second.bytes);
    partition.entries.erase(it);
    _unindex(partition, *record);
    return record;
}

boost::optional<repl::OpTime> SessionTable::upsert(Record record) {
    const auto& lsid = record->getSessionId();
    const auto& parentLsid = record->getParentSessionId();
    // A child's parent index entry is kept in the child's partition, and getChildren() looks it up
    // in the parent's.
    tassert(13976300,
            "A session record's parentLsid must have the same id as its lsid",
            !parentLsid || parentLsid->getId() == lsid.getId());

    const auto bytes = estimateBytes(*record);

    // Destroyed after the partition is unlocked.
    Record replaced;

    auto& partition = _partitionFor(lsid);
    LockedPartition lk(partition.mutex);

    auto [it, inserted] = partition.entries.try_emplace(lsid);
    auto& entry = it->second;
    if (inserted) {
        partition.numEntries.fetchAndAddRelaxed(1);
    } else {
        if (record->getLastWriteOpTime() < entry.record->getLastWriteOpTime()) {
            return entry.record->getLastWriteOpTime();
        }
        _unindex(partition, *entry.record);
        partition.numBytes.fetchAndSubtractRelaxed(entry.bytes);
        replaced = std::move(entry.record);
    }

    _index(partition, *record);
    partition.numBytes.fetchAndAddRelaxed(bytes);
    entry = {std::move(record), bytes};
    return boost::none;
}

SessionTable::Record SessionTable::get(const LogicalSessionId& lsid) const {
    auto& partition = _partitionFor(lsid);
    LockedPartition lk(partition.mutex);
    auto it = partition.entries.find(lsid);
    return it == partition.entries.end() ? nullptr : it->second.record;
}

std::vector<SessionTable::Record> SessionTable::getChildren(
    const LogicalSessionId& parentLsid) const {
    std::vector<Record> children;

    auto& partition = _partitionFor(parentLsid);
    LockedPartition lk(partition.mutex);
    auto it = partition.children.find(parentLsid);
    if (it == partition.children.end()) {
        return children;
    }
    children.reserve(it->second.size());
    for (const auto& childLsid : it->second) {
        auto childIt = partition.entries.find(childLsid);
        invariant(childIt != partition.entries.end());
        children.push_back(childIt->second.record);
    }
    return children;
}

std::vector<SessionTable::Record> SessionTable::getOpenTransactions() const {
    std::vector<Record> openTransactions;
    for (const auto& partitionPtr : _partitions) {
        auto& partition = *partitionPtr;
        LockedPartition lk(partition.mutex);
        for (const auto& lsid : partition.openTransactions) {
            auto it = partition.entries.find(lsid);
            invariant(it != partition.entries.end());
            openTransactions.push_back(it->second.record);
        }
    }
    return openTransactions;
}

std::vector<SessionTable::Record> SessionTable::getAllRecords() const {
    std::vector<Record> records;
    for (const auto& partition : _partitions) {
        LockedPartition lk(partition->mutex);
        for (const auto& [lsid, entry] : partition->entries) {
            records.push_back(entry.record);
        }
    }
    return records;
}

bool SessionTable::remove(const LogicalSessionId& lsid) {
    // Destroyed after the partition is unlocked.
    Record removed;

    auto& partition = _partitionFor(lsid);
    LockedPartition lk(partition.mutex);
    auto it = partition.entries.find(lsid);
    if (it == partition.entries.end()) {
        return false;
    }
    removed = _erase(partition, it);
    return true;
}

bool SessionTable::removeIfOlderThan(const LogicalSessionId& lsid, const repl::OpTime& opTime) {
    // Destroyed after the partition is unlocked.
    Record removed;

    auto& partition = _partitionFor(lsid);
    LockedPartition lk(partition.mutex);
    auto it = partition.entries.find(lsid);
    if (it == partition.entries.end() || !(it->second.record->getLastWriteOpTime() < opTime)) {
        return false;
    }
    removed = _erase(partition, it);
    return true;
}

int64_t SessionTable::removeAllAtOrBefore(const Timestamp& ts) {
    int64_t numRemoved = 0;
    for (const auto& partitionPtr : _partitions) {
        auto& partition = *partitionPtr;
        // Destroyed after the partition is unlocked.
        std::vector<Record> removed;

        LockedPartition lk(partition.mutex);
        for (auto it = partition.entries.begin(); it != partition.entries.end();) {
            const auto& record = *it->second.record;
            if (record.getLastWriteOpTime().getTimestamp() <= ts && !isOpenTransaction(record)) {
                // absl::node_hash_map::erase() never rehashes, so 'it', already advanced, stays
                // valid.
                removed.push_back(_erase(partition, it++));
            } else {
                ++it;
            }
        }
        numRemoved += removed.size();
    }
    return numRemoved;
}

int64_t SessionTable::getNumEntries() const {
    int64_t numEntries = 0;
    for (const auto& partition : _partitions) {
        numEntries += partition->numEntries.loadRelaxed();
    }
    return numEntries;
}

int64_t SessionTable::getNumBytes() const {
    int64_t recordBytes = 0;
    for (const auto& partition : _partitions) {
        recordBytes += partition->numBytes.loadRelaxed();
    }
    return recordBytes + static_cast<int64_t>(_context.allocated());
}

void SessionTable::withPartitionLocked_forTest(const LogicalSessionId& lsid,
                                               const std::function<void()>& fn) const {
    LockedPartition lk(_partitionFor(lsid).mutex);
    fn();
}

}  // namespace mongo
