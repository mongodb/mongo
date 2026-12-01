// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/collection_crud/container_write.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/sorter/sorter.h"
#include "mongo/db/sorter/sorter_template_defs.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/spill_util.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/platform/overflow_arithmetic.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/bufreader.h"
#include "mongo/util/modules.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

[[MONGO_MOD_PUBLIC]];
namespace mongo::sorter {

/**
 * Callbacks to be run upon spilling, including merging spills.
 */
struct [[MONGO_MOD_OPEN]] SpillCallbacks {
    virtual ~SpillCallbacks() = default;
    // Run before performing any spilling.
    virtual void preSpill() {}
    // Run after completing spilling.
    virtual void postSpill() {}
    // Run after each spilled range is complete. While merging spills this happens before deleting
    // the merged-from ranges.
    virtual void onSpill() {}
    // Run in between each batch boundary while spilling.
    virtual void onSpillBatch() {}
    // Run once per committed chunk of a spill or a merge, with the serialized size of the entries
    // that chunk wrote. This runs with locks still held, so implementations should only account
    // for the bytes here and do any pacing wait from 'onSpillBatch', which runs while yielded.
    virtual void onChunkWritten(int64_t bytesWritten) {}
};

template <typename Key, typename Value>
class ContainerIterator : public Iterator<Key, Value> {
public:
    /**
     * Constructs an iterator using the given cursor, from `start` (inclusive) up to `end`
     * (exclusive).
     */
    ContainerIterator(std::unique_ptr<IntegerKeyedContainer::Cursor> cursor,
                      int64_t start,
                      int64_t end,
                      Iterator<Key, Value>::Settings settings,
                      const size_t checksum,
                      const SorterChecksumVersion checksumVersion)
        : ContainerIterator(std::move(cursor),
                            start,
                            start,
                            end,
                            std::move(settings),
                            checksum,
                            0,
                            checksumVersion) {}

    /**
     * Constructs an iterator using the given cursor, from `start` (inclusive) up to `end`
     * (exclusive), currently positioned at `position`.
     */
    ContainerIterator(std::unique_ptr<IntegerKeyedContainer::Cursor> cursor,
                      int64_t start,
                      int64_t position,
                      int64_t end,
                      Iterator<Key, Value>::Settings settings,
                      size_t checksum,
                      size_t currentChecksum,
                      SorterChecksumVersion checksumVersion)
        : _cursor(std::move(cursor)),
          _start(start),
          _position(position),
          _end(end),
          _settings(std::move(settings)),
          _checksumCalculator(checksumVersion, currentChecksum),
          _consumedPosition(position),
          _consumedChecksum(currentChecksum),
          _originalChecksum(checksum) {}

    bool more() override {
        return _positioned ? _position < _end - 1 : _position < _end;
    }

    std::pair<Key, Value> next() override {
        auto result = _next();
        BufReader reader{result.data(), static_cast<unsigned>(result.size())};
        _checksumCalculator.addData(result.data(), result.size());
        _compareChecksums();
        _consume();

        return {Key::deserializeForSorter(reader, _settings.first),
                Value::deserializeForSorter(reader, _settings.second)};
    }

    Key nextWithDeferredValue() override {
        uassert(
            10896301, "Must follow nextWithDeferredValue with getDeferredValue", !_deferredValue);

        auto result = _next();
        BufReader reader{result.data(), static_cast<unsigned>(result.size())};
        _checksumCalculator.addData(result.data(), result.size());
        _compareChecksums();

        auto key = Key::deserializeForSorter(reader, _settings.first);
        // Eagerly deserialize the value so it owns its own memory. Otherwise, it could become
        // invalidated by a cursor reset.
        _deferredValue = Value::deserializeForSorter(reader, _settings.second);

        return std::move(key);
    }

    Value getDeferredValue() override {
        uassert(
            10896303, "Must precede getDeferredValue with nextWithDeferredValue", _deferredValue);

        _consume();
        auto value = std::move(*_deferredValue);
        _deferredValue = boost::none;
        return value;
    }

    const Key& peek() override {
        MONGO_UNREACHABLE_TASSERT(10896305);
    }

    SorterRange getRange() const override {
        SorterRange range{_start, _end, static_cast<int64_t>(_originalChecksum)};
        if (_anyConsumed || _position != _start) {
            range.setCurrent(_anyConsumed ? _consumedPosition + 1 : _position);
            range.setCurrentChecksum(_consumedChecksum);
        }
        return range;
    }

    bool spillable() const override {
        return false;
    }

    std::unique_ptr<Iterator<Key, Value>> spill(
        const SortOptions& opts, const typename Sorter<Key, Value>::Settings& settings) override {
        MONGO_UNREACHABLE_TASSERT(10896307);
    }

private:
    std::span<const char> _next() {
        if (!_positioned) {
            auto result = _cursor->find(_position);
            uassert(10896300,
                    fmt::format("Sorter container unexpectedly missing key {}", _position),
                    result);
            _positioned = true;
            return *result;
        }

        auto result = _cursor->next();
        uassert(11786000,
                fmt::format("Sorter container unexpectedly reached end before key {}", _position),
                result);
        ++_position;
        if (result->first != _position) {
            // A write conflict may have reset this cursor.
            auto found = _cursor->find(_position);
            uassert(11786001,
                    fmt::format("Sorter container missing expected key {}", _position),
                    found);
            return *found;
        }
        return result->second;
    }

    void _compareChecksums() {
        if (!more() && _originalChecksum != _checksumCalculator.checksum()) {
            fassert(11605900,
                    Status(ErrorCodes::Error::ChecksumMismatch,
                           "Data read from container does not match what was written to container. "
                           "Possible corruption of data."));
        }
    }

    void _consume() {
        _consumedPosition = _position;
        _consumedChecksum = _checksumCalculator.checksum();
        _anyConsumed = true;
    }

    std::unique_ptr<IntegerKeyedContainer::Cursor> _cursor;
    int64_t _start;
    int64_t _position;
    int64_t _end;
    bool _positioned = false;
    Iterator<Key, Value>::Settings _settings;
    boost::optional<Value> _deferredValue;

    // Checksum value that is updated with each read of a data object from a container. We can
    // compare this value with _originalChecksum to check for data corruption if and only if the
    // ContainerIterator is exhausted.
    SorterChecksumCalculator _checksumCalculator;

    // The "consumed" position and checksum, advanced only when a key/value is done being used.
    int64_t _consumedPosition;
    size_t _consumedChecksum;
    bool _anyConsumed = false;

    // Checksum value retrieved from SortedContainerWriter that was calculated as data was spilled
    // to disk. This is not modified, and is only used for comparison against _afterReadChecksum
    // when the ContainerIterator is exhausted to ensure no data corruption.
    const size_t _originalChecksum;
};

/**
 * Appends a pre-sorted range of data to a container and hands back an Iterator over the range.
 */
template <typename Key, typename Value>
class SortedContainerWriter final : public SortedStorageWriter<Key, Value> {
public:
    typedef sorter::Iterator<Key, Value> Iterator;
    using Settings = SortedStorageWriter<Key, Value>::Settings;

    SortedContainerWriter(OperationContext& opCtx,
                          RecoveryUnit& ru,
                          IntegerKeyedContainer& container,
                          SorterContainerStats& containerStats,
                          const SortOptions& opts,
                          int64_t nextKey,
                          SorterChecksumVersion checksumVersion,
                          const Settings& settings)
        : SortedStorageWriter<Key, Value>(opts, settings, checksumVersion),
          _opCtx(opCtx),
          _ru(ru),
          _container(container),
          _containerStats(containerStats),
          _nextKey(nextKey),
          _rangeStartKey(nextKey) {}

    /*
     * Serializes a single KV pair and inserts it into the container within its own write unit of
     * work, advancing the container key range.
     */
    void addAlreadySorted(const Key& key, const Value& val) override {
        BufBuilder buffer;
        key.serializeForSorter(buffer);
        val.serializeForSorter(buffer);

        const auto size = static_cast<size_t>(buffer.len());
        const std::span<const char> value =
            size == 0 ? std::span<const char>{} : std::span<const char>(buffer.buf(), size);

        WriteUnitOfWork wuow(&_opCtx);
        if (!_writeableGuarantee) {
            _writeableGuarantee.emplace(
                container_write::CanAcceptContainerWritesGuarantee::assertCanAcceptContainerWrites(
                    &_opCtx));
            _ru.onCommit([this](OperationContext*, boost::optional<Timestamp>) {
                _writeableGuarantee.reset();
            });
            _ru.onRollback([this](OperationContext*) { _writeableGuarantee.reset(); });
        }
        _ru.onCommit([this, size](OperationContext*, boost::optional<Timestamp>) {
            // The container-based sorter does not compress in the sorter layer, so report the same
            // value for compressed and uncompressed bytes.
            _containerStats.addSpilledDataSize(size);
            _containerStats.addSpilledDataSizeUncompressed(size);
            _containerStats.incrementNumSpilledEntries();
        });
        _ru.onRollback([this](OperationContext*) { --_nextKey; });
        uassertStatusOK(container_write::insert(&_opCtx,
                                                _ru,
                                                _container,
                                                _nextKey++,
                                                value,
                                                _writeableGuarantee,
                                                container_write::NonexistentKeyGuarantee{}));
        if (size > 0) {
            this->_checksumCalculator.addUncommittedData(buffer.buf(), size);
        }
        if (!_uncommittedChecksum) {
            _uncommittedChecksum = true;
            _ru.onCommit([this](OperationContext*, boost::optional<Timestamp>) {
                this->_checksumCalculator.commit();
                _uncommittedChecksum = false;
            });
            _ru.onRollback([this](OperationContext*) {
                this->_checksumCalculator.abort();
                _uncommittedChecksum = false;
            });
        }
        wuow.commit();
        _lastWrittenKVBufferSize = size;
    }

    /**
     * How much a call to SortedStorageWriter::addAlreadySorted() wrote: the number of KV pairs and
     * their total serialized size. A range-accepting overload may write fewer pairs than it was
     * given.
     */
    struct AddAlreadySortedResult {
        size_t kvPairsWritten{0};
        int64_t bytesWritten{0};
    };

    /**
     * Provides a version of addAlreadySorted for internal class use that returns the size of the
     * buffer written.
     */
    [[nodiscard]] AddAlreadySortedResult addAlreadySortedWrapper(const Key& key, const Value& val) {
        _lastWrittenKVBufferSize = 0;
        addAlreadySorted(key, val);
        return {.kvPairsWritten = 1, .bytesWritten = _lastWrittenKVBufferSize};
    }

    /**
     * Serializes a range of pre-sorted KV pairs and inserts them into the container as a single
     * batched write -- the container reuses one cursor for the whole range, and the oplog entries
     * for the consecutive keys collapse into one -- advancing the container key range.
     *
     * Stops once appending another entry would make the serialized size of the batch reach
     * 'maxBytes', so the batch never exceeds 'maxBytes' except that the first entry is always
     * written in full, even if it alone is larger than 'maxBytes'.
     * Returns the number of entries written, which is less than 'data.size()' if 'maxBytes' was
     * reached.
     */
    [[nodiscard]] AddAlreadySortedResult addAlreadySortedBatch(
        std::span<const std::pair<Key, Value>> data,
        int64_t maxBytes,
        boost::optional<container_write::CanAcceptContainerWritesGuarantee> wg = boost::none) {
        if (data.empty()) {
            return {.kvPairsWritten = 0, .bytesWritten = 0};
        }

        // Serialize into one buffer, recording each entry's extent, until the byte budget is met.
        // The spans can only be formed once the buffer has stopped growing, since appending to it
        // may reallocate.
        BufBuilder buffer;
        const auto [extents, bytesInExtents] = std::invoke([&] {
            std::vector<std::pair<int, int>> extents;
            extents.reserve(data.size());
            for (auto&& [key, val] : data) {
                const int start = buffer.len();
                key.serializeForSorter(buffer);
                val.serializeForSorter(buffer);
                const int len = buffer.len() - start;
                // Roll back and stop before this entry if it would push the batch over budget,
                // unless it is the first entry: at least one entry is always written, however
                // large, so the caller never spins without making progress.
                if (!extents.empty() && start + len > maxBytes) {
                    buffer.setlen(start);
                    break;
                }
                extents.push_back({start, len});
                if (buffer.len() >= maxBytes) {
                    break;
                }
            }
            return std::pair{extents, buffer.len()};
        });

        const int64_t rangeStart = _nextKey;
        const auto count = static_cast<int64_t>(extents.size());
        const auto totalSize = static_cast<int64_t>(buffer.len());
        int64_t rangeEnd;
        uassert(10896400,
                "Sorter container key range overflowed",
                !overflow::add(rangeStart, count, &rangeEnd));

        std::vector<int64_t> keys(extents.size());
        std::vector<std::span<const char>> values(extents.size());
        for (size_t i = 0; i < extents.size(); ++i) {
            const auto [start, len] = extents[i];
            values[i] = len == 0 ? std::span<const char>{}
                                 : std::span<const char>(buffer.buf() + start, len);
            keys[i] = rangeStart + static_cast<int64_t>(i);
        }

        WriteUnitOfWork wuow(&_opCtx);
        _ru.onCommit([this, totalSize, count](OperationContext*, boost::optional<Timestamp>) {
            // The container-based sorter does not compress in the sorter layer, so report the same
            // value for compressed and uncompressed bytes.
            _containerStats.addSpilledDataSize(totalSize);
            _containerStats.addSpilledDataSizeUncompressed(totalSize);
            _containerStats.incrementNumSpilledEntries(count);
        });
        _ru.onRollback([this, rangeStart](OperationContext*) { _nextKey = rangeStart; });
        uassertStatusOK(container_write::insert(&_opCtx,
                                                _ru,
                                                _container,
                                                std::span<const int64_t>{keys},
                                                std::span<const std::span<const char>>{values},
                                                wg,
                                                container_write::NonexistentKeyGuarantee{}));
        _nextKey = rangeEnd;

        // The reader checksums each container entry separately, so the chunk boundaries here must
        // match it one entry at a time.
        for (const auto& [start, len] : extents) {
            if (len > 0) {
                this->_checksumCalculator.addUncommittedData(buffer.buf() + start, len);
            }
        }
        if (!_uncommittedChecksum) {
            _uncommittedChecksum = true;
            _ru.onCommit([this](OperationContext*, boost::optional<Timestamp>) {
                this->_checksumCalculator.commit();
                _uncommittedChecksum = false;
            });
            _ru.onRollback([this](OperationContext*) {
                this->_checksumCalculator.abort();
                _uncommittedChecksum = false;
            });
        }
        wuow.commit();

        return {.kvPairsWritten = extents.size(), .bytesWritten = bytesInExtents};
    }

    std::shared_ptr<Iterator> done() override {
        return std::make_shared<ContainerIterator<Key, Value>>(_container.getCursor(_ru),
                                                               _rangeStartKey,
                                                               _nextKey,
                                                               this->_settings,
                                                               this->_checksumCalculator.checksum(),
                                                               this->_checksumCalculator.version());
    }
    std::unique_ptr<Iterator> doneUnique() override {
        return std::make_unique<ContainerIterator<Key, Value>>(_container.getCursor(_ru),
                                                               _rangeStartKey,
                                                               _nextKey,
                                                               this->_settings,
                                                               this->_checksumCalculator.checksum(),
                                                               this->_checksumCalculator.version());
    }

    void writeChunk() override {};

private:
    OperationContext& _opCtx;
    RecoveryUnit& _ru;
    IntegerKeyedContainer& _container;
    SorterContainerStats& _containerStats;
    int64_t _nextKey;
    int64_t _rangeStartKey;
    bool _uncommittedChecksum = false;
    boost::optional<container_write::CanAcceptContainerWritesGuarantee> _writeableGuarantee;
    int _lastWrittenKVBufferSize{0};
};

template <typename Key, typename Value>
class ContainerBasedStorage final : public StorageBase<Key, Value> {
public:
    using Settings = StorageBase<Key, Value>::Settings;

    // Fixed per-cursor overhead not captured by the serialized entry size.
    // TODO(SERVER-124382): Re-evaluate the 2 KB estimate with profiling.
    static constexpr std::size_t kPerCursorOverheadBytes = 2 * 1024;

    ContainerBasedStorage(OperationContext& opCtx,
                          RecoveryUnit& ru,
                          IntegerKeyedContainer& container,
                          SorterContainerStats& stats,
                          int64_t currKey,
                          boost::optional<DatabaseName> dbName,
                          SorterChecksumVersion checksumVersion)
        : StorageBase<Key, Value>(std::move(dbName), checksumVersion),
          _opCtx(opCtx),
          _ru(ru),
          _container(container),
          _stats(stats),
          _currKey(currKey) {}

    std::unique_ptr<SortedStorageWriter<Key, Value>> makeWriter(const SortOptions& opts,
                                                                const Settings& settings) override {
        return std::make_unique<sorter::SortedContainerWriter<Key, Value>>(
            _opCtx, _ru, _container, _stats, opts, _currKey, this->getChecksumVersion(), settings);
    };

    size_t getIteratorSize() override {
        return sizeof(sorter::ContainerIterator<Key, Value>);
    };

    /**
     * Returns the estimated per-iterator memory cost during merge: the average serialized entry
     * size plus a fixed per-cursor overhead.
     */
    size_t getBufferSize() override {
        auto count = _stats.numSpilledEntries();
        if (count == 0) {
            return 0;
        }
        return static_cast<std::size_t>(_stats.bytesSpilledUncompressed() / count) +
            kPerCursorOverheadBytes;
    }

    std::shared_ptr<sorter::Iterator<Key, Value>> getSortedIterator(
        const SorterRange& range, const Settings& settings) override {
        return std::make_shared<ContainerIterator<Key, Value>>(
            _container.getCursor(_ru),
            range.getStart(),
            range.getCurrent().value_or(range.getStart()),
            range.getEnd(),
            settings,
            static_cast<size_t>(range.getChecksum()),
            static_cast<size_t>(range.getCurrentChecksum().value_or(0)),
            range.getChecksumVersion().value_or(this->getChecksumVersion()));
    };

    std::string getStorageIdentifier() override {
        return _container.ident()->getIdent();
    };

    /**
     * The lifetime of the container is managed by the user of the storage, so keeping is a
     * no-op.
     */
    void keep() override {};

    /**
     * Updates the key assigned for a KV pair for SortedContainerWriter creation.
     */
    void updateCurrKey(int64_t newKey) {
        _currKey = newKey;
    }

    void remove(int64_t key) {
        WriteUnitOfWork wuow{&_opCtx};
        uassertStatusOK(container_write::remove(&_opCtx, _ru, _container, key));
        wuow.commit();
    }

private:
    OperationContext& _opCtx;
    RecoveryUnit& _ru;
    IntegerKeyedContainer& _container;
    SorterContainerStats& _stats;
    int64_t _currKey;
};

template <typename Key, typename Value, typename Comparator>
class ContainerBasedSpiller : public SpillerBase<Key, Value, Comparator> {
public:
    using Settings = SpillerBase<Key, Value, Comparator>::Settings;

    ContainerBasedSpiller(OperationContext& opCtx,
                          RecoveryUnit& ru,
                          IntegerKeyedContainer& container,
                          int64_t startingKey,
                          SorterContainerStats& stats,
                          boost::optional<DatabaseName> dbName,
                          SorterChecksumVersion checksumVersion,
                          std::unique_ptr<SpillCallbacks> callbacks,
                          int64_t batchSize,
                          int64_t batchBytes,
                          int64_t minAvailableDiskBytesToSpill)
        : SpillerBase<Key, Value, Comparator>(
              std::make_unique<ContainerBasedStorage<Key, Value>>(
                  opCtx, ru, container, stats, startingKey, std::move(dbName), checksumVersion),
              minAvailableDiskBytesToSpill),
          _opCtx(opCtx),
          _ru(ru),
          _callbacks(std::move(callbacks)),
          _batchSize(batchSize),
          _batchBytes(batchBytes),
          _current(startingKey) {}

    ContainerBasedSpiller(OperationContext& opCtx,
                          RecoveryUnit& ru,
                          IntegerKeyedContainer& container,
                          SorterContainerStats& stats,
                          boost::optional<DatabaseName> dbName,
                          SorterChecksumVersion checksumVersion,
                          std::unique_ptr<SpillCallbacks> callbacks,
                          int64_t batchSize,
                          int64_t batchBytes,
                          int64_t minAvailableDiskBytesToSpill)
        : ContainerBasedSpiller(opCtx,
                                ru,
                                container,
                                /*startingKey=*/1,
                                stats,
                                std::move(dbName),
                                checksumVersion,
                                std::move(callbacks),
                                batchSize,
                                batchBytes,
                                minAvailableDiskBytesToSpill) {}

    void spill(const SortOptions& opts,
               const Settings& settings,
               std::span<std::pair<Key, Value>> data) override {
        _runWithSpillCallbacks([&] {
            SpillerBase<Key, Value, Comparator>::spill(opts, settings, data);
            _runOnSpill();
        });
    }

    int64_t spillIncrementally(const SortOptions& opts,
                               const Settings& settings,
                               std::span<std::pair<Key, Value>> data) override {
        if (data.empty()) {
            return 0;
        }

        return _runWithSpillCallbacks([&]() -> int64_t {
            // Hold the writer across calls so that the batches written by successive calls
            // land in one range instead of one range per call.
            if (!_writer) {
                _writer = this->_storage->makeWriter(opts, settings);
            }
            auto& containerWriter = *static_cast<SortedContainerWriter<Key, Value>*>(_writer.get());

            const auto batch =
                data.subspan(0, std::min<int64_t>(_batchSize, static_cast<int64_t>(data.size())));
            int64_t numWritten = 0;
            int64_t bytesWritten = 0;
            writeConflictRetry(&_opCtx,
                               _ru,
                               "ContainerBasedSpiller::spillIncrementally",
                               NamespaceString::kEmpty,
                               [&] {
                                   WriteUnitOfWork wuow{&_opCtx};
                                   const auto result =
                                       containerWriter.addAlreadySortedBatch(batch, _batchBytes);
                                   numWritten = result.kvPairsWritten;
                                   bytesWritten = result.bytesWritten;
                                   wuow.commit();
                               });
            _runOnChunkWritten(bytesWritten);

            _current += numWritten;
            _containerBasedStorage().updateCurrKey(_current);

            if (numWritten == static_cast<int64_t>(data.size())) {
                // The whole of 'data' has been written: this logical spill is complete.
                this->_iterators.push_back(_writer->done());
                _writer.reset();
                _runOnSpill();
            } else {
                _runOnSpillBatch();
            }

            return numWritten;
        });
    }

    void mergeSpills(const SortOptions& opts,
                     const Settings& settings,
                     SorterStats& stats,
                     Comparator comp,
                     std::size_t numTargetedSpills,
                     std::size_t maxSpillsPerMerge) override {
        _runWithSpillCallbacks([&] {
            _mergeSpills(opts, settings, stats, comp, numTargetedSpills, maxSpillsPerMerge);
        });
    }

    boost::filesystem::path getSpillDir() override {
        std::string storageIdentifier = this->getStorage().getStorageIdentifier();
        auto dir = ident::getDirectory(storageIdentifier);
        boost::filesystem::path path{storageGlobalParams.dbpath};
        if (!dir.empty()) {
            path /= std::string{dir};
        }
        return path;
    };

    // TODO SERVER-125808: Tighten the memory consumption bounds of container-based spillWithHeap().
    std::shared_ptr<sorter::Iterator<Key, Value>> spillWithHeap(
        const SortOptions& opts,
        const Settings& settings,
        std::priority_queue<std::pair<Key, Value>,
                            std::vector<std::pair<Key, Value>>,
                            Greater<Key, Value, Comparator>>& heap) override {
        std::vector<std::pair<Key, Value>> data;
        data.reserve(heap.size());
        while (!heap.empty()) {
            data.push_back(heap.top());
            heap.pop();
        }
        // Using _spill() allows us to re-use the _current bookkeeping required by the
        // container-based spiller.
        return _runWithSpillCallbacks([&] { return _spill(opts, settings, data)->done(); });
    }

private:
    void _runOnChunkWritten(int64_t bytesWritten) {
        if (_callbacks) {
            _callbacks->onChunkWritten(bytesWritten);
        }
    }

    void _runOnSpill() {
        if (_callbacks) {
            _callbacks->onSpill();
        }
    }

    void _runOnSpillBatch() {
        if (_callbacks) {
            _callbacks->onSpillBatch();
        }
    }

    void _runPreSpill() {
        if (_callbacks) {
            _callbacks->preSpill();
        }
    }

    void _runPostSpill() {
        if (_callbacks) {
            _callbacks->postSpill();
        }
    }

    template <typename Fn>
    auto _runWithSpillCallbacks(Fn&& fn) {
        _runPreSpill();
        ScopeGuard postGuard([this] {
            // Only reached when an exception is propagating out of the spill, so restoring whatever
            // state 'postSpill' owns is best-effort: the in-flight exception is what the caller
            // needs to see, and ~ScopeGuard is noexcept, so letting a second exception escape here
            // would terminate the process. A postSpill that restores a plan executor throws when
            // the operation has been interrupted, which is exactly the case that unwinds a spill
            // that is being paced by a throttle.
            try {
                _runPostSpill();
            } catch (const DBException&) {
            }
        });
        if constexpr (std::is_void_v<std::invoke_result_t<Fn&>>) {
            fn();
            // On the success path a postSpill failure is a real error and must propagate.
            postGuard.dismiss();
            _runPostSpill();
        } else {
            auto result = fn();
            // On the success path a postSpill failure is a real error and must propagate.
            postGuard.dismiss();
            _runPostSpill();
            return result;
        }
    }

    void _mergeSpills(const SortOptions& opts,
                      const Settings& settings,
                      SorterStats& stats,
                      Comparator comp,
                      std::size_t numTargetedSpills,
                      std::size_t maxSpillsPerMerge) {
        while (this->_iterators.size() > numTargetedSpills) {
            // Copy the current iterators so the merged-from iterators stay alive for the entire
            // outer pass even after we erase them from _iterators below.
            auto oldIters = this->_iterators;
            for (size_t i = 0; i < oldIters.size(); i += maxSpillsPerMerge) {
                const auto count = std::min(maxSpillsPerMerge, oldIters.size() - i);
                const auto spillsToMerge = std::span(oldIters).subspan(i, count);
                validateMergeSpillRanges<Key, Value>(spillsToMerge);

                // For container-based spilling we append merged data back into the same container
                // range, so we rely on _minAvailableDiskBytesToSpill as a lower bound instead of
                // estimating per-merge byte usage.
                uassertStatusOK(ensureSufficientDiskSpaceForSpilling(
                    this->getSpillDir(),
                    static_cast<int64_t>(this->_minAvailableDiskBytesToSpill)));

                auto mergeIterator = sorter::merge<Key, Value>(spillsToMerge, opts, comp);
                auto writer = this->_storage->makeWriter(opts, settings);

                const int64_t deleteRangeStart = spillsToMerge.front()->getRange().getStart();
                const int64_t deleteRangeEnd = spillsToMerge.back()->getRange().getEnd();
                const int64_t numSourceRows = deleteRangeEnd - deleteRangeStart;

                int64_t numSpilled = 0;

                std::vector<std::pair<Key, Value>> batch;
                batch.reserve(_batchSize);
                auto& containerWriter =
                    *static_cast<SortedContainerWriter<Key, Value>*>(writer.get());
                while (mergeIterator->more()) {
                    // Drain the merge iterator into the buffer under its own write conflict retry,
                    // separate from the writes below, so that a retried write re-writes the same
                    // pairs rather than consuming more from the iterator. 'batch' is cleared
                    // outside the retry and the loop is bounded by its size, so a retried read
                    // tops the buffer back up rather than dropping already-consumed pairs.
                    batch.clear();
                    writeConflictRetry(&_opCtx,
                                       _ru,
                                       "ContainerBasedSpiller::mergeSpills_read"sv,
                                       NamespaceString::kEmpty,
                                       [&] {
                                           while (mergeIterator->more() &&
                                                  static_cast<int64_t>(batch.size()) < _batchSize) {
                                               batch.push_back(mergeIterator->next());
                                           }
                                       });

                    // A byte-heavy buffer may take more than one batched write, since
                    // addAlreadySortedBatch stops once it reaches '_batchBytes'.
                    for (size_t i = 0, written = 0; i < batch.size(); i += written) {
                        const std::span<const std::pair<Key, Value>> pairsToWrite =
                            std::span(batch).subspan(i);
                        int64_t bytesWritten = 0;
                        writeConflictRetry(&_opCtx,
                                           _ru,
                                           "ContainerBasedSpiller::mergeSpills_insert"sv,
                                           NamespaceString::kEmpty,
                                           [&] {
                                               WriteUnitOfWork wuow{&_opCtx};
                                               // A write conflict re-writes the whole chunk, so
                                               // both counts are overwritten rather than
                                               // accumulated.
                                               const auto result =
                                                   containerWriter.addAlreadySortedBatch(
                                                       pairsToWrite, _batchBytes);
                                               written = result.kvPairsWritten;
                                               bytesWritten = result.bytesWritten;
                                               wuow.commit();
                                           });
                        // Outside the write unit of work. This only reports the bytes written;
                        // any pacing wait is done by the callback owner at a yield point.
                        _runOnChunkWritten(bytesWritten);
                    }
                    numSpilled += batch.size();
                }
                invariant((opts.limit) ? numSpilled <= numSourceRows : numSpilled == numSourceRows);

                this->_iterators.erase(this->_iterators.begin(),
                                       std::next(this->_iterators.begin(), count));
                this->_iterators.push_back(writer->done());

                _runOnSpill();

                // TODO(SERVER-117546): Use a truncate rather than individual deletes.
                for (int64_t batchStart = deleteRangeStart; batchStart < deleteRangeEnd;
                     batchStart += _batchSize) {
                    auto batchEnd = std::min(batchStart + _batchSize, deleteRangeEnd);
                    writeConflictRetry(&_opCtx,
                                       _ru,
                                       "ContainerBasedSpiller::mergeSpills_remove",
                                       NamespaceString::kEmpty,
                                       [&] {
                                           WriteUnitOfWork wuow{&_opCtx};
                                           for (int64_t key = batchStart; key < batchEnd; ++key) {
                                               _containerBasedStorage().remove(key);
                                           }
                                           wuow.commit();
                                       });
                }

                _current += numSpilled;
                _containerBasedStorage().updateCurrKey(_current);

                stats.incrementMergedSpills();
                stats.incrementSpilledRanges();
                stats.incrementSpilledKeyValuePairs(numSpilled);
            }
        }
    }

    ContainerBasedStorage<Key, Value>& _containerBasedStorage() {
        return *static_cast<ContainerBasedStorage<Key, Value>*>(this->_storage.get());
    }

    std::unique_ptr<SortedStorageWriter<Key, Value>> _spill(
        const SortOptions& opts,
        const Settings& settings,
        std::span<std::pair<Key, Value>> data) override {

        auto writer = this->_storage->makeWriter(opts, settings);
        auto& containerWriter = *static_cast<SortedContainerWriter<Key, Value>*>(writer.get());

        for (size_t i = 0, lastBatchSize = 0; i < data.size(); i += lastBatchSize) {
            const auto batch =
                data.subspan(i, i + _batchSize < data.size() ? _batchSize : std::dynamic_extent);
            int64_t lastBatchBytes = 0;
            writeConflictRetry(
                &_opCtx, _ru, "ContainerBasedSpiller::_spill", NamespaceString::kEmpty, [&] {
                    WriteUnitOfWork wuow{&_opCtx};
                    // Write spills as a batch, save the count of pairs written to increment the
                    // counter for the next subspan. A write conflict retries the whole chunk, so
                    // both counts are overwritten rather than accumulated.
                    const auto result = containerWriter.addAlreadySortedBatch(batch, _batchBytes);
                    lastBatchSize = result.kvPairsWritten;
                    lastBatchBytes = result.bytesWritten;
                    wuow.commit();
                });
            // Outside the write unit of work. This only reports the bytes written; any pacing
            // wait is done by the callback owner in 'onSpillBatch', where it can sleep during the
            // yield.
            _runOnChunkWritten(lastBatchBytes);

            if (i + lastBatchSize < data.size()) {
                _runOnSpillBatch();
            }
        }

        _current += data.size();
        _containerBasedStorage().updateCurrKey(_current);

        return std::move(writer);
    }

    OperationContext& _opCtx;
    RecoveryUnit& _ru;
    std::unique_ptr<SpillCallbacks> _callbacks;
    std::unique_ptr<SortedStorageWriter<Key, Value>> _writer;
    int64_t _batchSize;
    int64_t _batchBytes;
    int64_t _current;
};

}  // namespace mongo::sorter
