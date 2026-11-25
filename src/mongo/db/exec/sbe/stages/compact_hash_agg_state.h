// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/row.h"
#include "mongo/util/modules.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>

namespace mongo::sbe {

/**
 * Typed offset of one accumulator state within a group's byte buffer. CompactStateLayout::add()
 * returns it, and the same position works for every group's buffer. This class exists to hide
 * reinterpret_cast implementation details. These states are constructed and destroyed in place
 * with std::construct_at and std::destroy_at.
 */
template <typename T>
class CompactStatePosition {
public:
    using value_type = T;

    CompactStatePosition() = default;

    value_type& operator()(std::byte* buffer) const {
        return *std::launder(_asValue(buffer, _offset));
    }

    const value_type& operator()(const std::byte* buffer) const {
        return *std::launder(_asValue(buffer, _offset));
    }

    size_t offset() const {
        return _offset;
    }

private:
    friend class CompactStateLayout;

    explicit CompactStatePosition(size_t offset) : _offset(offset) {}

    static value_type* _asValue(std::byte* buffer, size_t offset) {
        return reinterpret_cast<value_type*>(buffer + offset);
    }

    static const value_type* _asValue(const std::byte* buffer, size_t offset) {
        return reinterpret_cast<const value_type*>(buffer + offset);
    }

    static void construct(std::byte* buffer, size_t offset) {
        std::construct_at(_asValue(buffer, offset));
    }

    static void destroy(std::byte* buffer, size_t offset) {
        std::destroy_at(std::launder(_asValue(buffer, offset)));
    }

    size_t _offset = 0;
};

/**
 * This class defines the in-memory schema of a $group stage's accumulator states. This object
 * exists once per $group stage, not once per distinct group. New state entries are added with
 * add<T>(). Once every state is added, the layout moves into a CompactStateTable or
 * CompactStateVector, which creates and destroys each group's states from it.
 */
class CompactStateLayout {
public:
    /**
     * Add a default-constructible accumulator state of type T to the next position in the schema.
     * Returns the position of the state in each buffer.
     */
    template <typename T>
    CompactStatePosition<T> add() {
        // Ensure the new entry is aligned appropriately. Entries can have different alignments from
        // each other. Relies on alignments being powers of two.
        Entry entry{(_size + alignof(T) - 1) & ~(alignof(T) - 1),
                    &CompactStatePosition<T>::construct,
                    std::is_trivially_destructible_v<T> ? nullptr
                                                        : &CompactStatePosition<T>::destroy};
        _entries.push_back(entry);
        _triviallyDestructible = _triviallyDestructible && !entry.destroyFn;
        _size = entry.offset + sizeof(T);
        // The alignment of the layout is the greatest alignment of any individual entry.
        _alignment = std::max(_alignment, alignof(T));
        return CompactStatePosition<T>{entry.offset};
    }

    size_t size() const {
        return _size;
    }

    size_t alignment() const {
        return _alignment;
    }

    bool triviallyDestructible() const {
        return _triviallyDestructible;
    }

    size_t heapSize() const {
        return _entries.capacity() * sizeof(Entry);
    }

private:
    friend class CompactStateTable;
    friend class CompactStateVector;

    struct Deleter;
    using OwnedStates = std::unique_ptr<std::byte, Deleter>;

    struct Entry {
        void construct(std::byte* buffer) const {
            constructFn(buffer, offset);
        }

        void destroy(std::byte* buffer) const {
            if (destroyFn) {
                destroyFn(buffer, offset);
            }
        }

        size_t offset;
        void (*constructFn)(std::byte*, size_t);
        void (*destroyFn)(std::byte*, size_t);
    };

    /**
     * Allocates a buffer and constructs its states. If a constructor throws, frees the buffer.
     */
    OwnedStates create() const;

    /**
     * Allocates an uninitialized buffer. Returns nullptr when there are no accumulators.
     */
    std::byte* allocate() const;

    /**
     * Frees a buffer from allocate() whose states are already destroyed. Accepts nullptr.
     */
    void deallocate(std::byte* buffer) const;

    /**
     * Constructs states in an allocated buffer. If one of the state constructors throws, destroys
     * the states constructed so far but leaves the buffer allocated.
     */
    void construct(std::byte* buffer) const;

    /**
     * Destroys the accumulator states without freeing the buffer.
     */
    void destroyStates(std::byte* buffer) const {
        destroyStates(buffer, _entries.size());
    }

    /**
     * Destroys the first 'built' accumulator states in reverse order.
     */
    void destroyStates(std::byte* buffer, size_t built) const;

    /**
     * Destroys the accumulator states and frees the buffer.
     */
    void destroy(std::byte* buffer) const {
        destroyStates(buffer);
        deallocate(buffer);
    }

    std::vector<Entry> _entries;
    size_t _size = 0;
    size_t _alignment = 1;
    bool _triviallyDestructible = true;
};

/**
 * The hash table structure used for compact SBE $group. It maps each group-by key to the buffer of
 * that group's accumulator states.
 */
class CompactStateTable {
public:
    using Map = absl::flat_hash_map<value::MaterializedRow,
                                    std::byte*,
                                    value::MaterializedRowHasher,
                                    value::MaterializedRowEq>;
    using iterator = Map::iterator;

    /**
     * The table owns 'layout' and uses it to create and destroy each group's states. 'hasher' and
     * 'eq' decide which group-by keys are the same group, for example under a collation.
     */
    explicit CompactStateTable(CompactStateLayout layout,
                               value::MaterializedRowHasher hasher = value::MaterializedRowHasher{},
                               value::MaterializedRowEq eq = value::MaterializedRowEq{})
        : _layout(std::move(layout)), _map(0, std::move(hasher), std::move(eq)) {}

    CompactStateTable(const CompactStateTable&) = delete;
    CompactStateTable& operator=(const CompactStateTable&) = delete;

    ~CompactStateTable() {
        clear();
    }

    const CompactStateLayout& layout() const {
        return _layout;
    }

    iterator findOrInsert(const value::MaterializedRow& key);

    void clear();

    iterator begin() {
        return _map.begin();
    }

    iterator end() {
        return _map.end();
    }

    size_t size() const {
        return _map.size();
    }

    bool empty() const {
        return _map.empty();
    }

private:
    const CompactStateLayout _layout;
    Map _map;
};

/**
 * A vector-backed structure used by SBE streaming group to store accumulator states with a lookup
 * by group-by key. Intended for repeatedly accumulating a small number of groups, emitting them as
 * a batch, and reusing the allocated buffers for a new batch of groups. Once allocated, key and
 * accumulator buffers are saved and reused until the vector is cleared.
 *
 * The vector stores up to kInlineCapacity elements inline, then may require allocating from the
 * heap, so this should be enough to hold the typical number of in-flight groups.
 */
class CompactStateVector {
public:
    // Size based on the max number of parallel groups expected by StreamingAggStage,
    // 2^4 + 1 (at most 2^4 groups in a cluster + 1 group from the next)
    static constexpr size_t kInlineCapacity = 17;

    using Entry = std::pair<value::MaterializedRow, std::byte*>;
    using Vector = absl::InlinedVector<Entry, kInlineCapacity>;
    using iterator = Vector::iterator;

    explicit CompactStateVector(CompactStateLayout layout) : _layout(std::move(layout)) {}

    CompactStateVector(const CompactStateVector&) = delete;
    CompactStateVector& operator=(const CompactStateVector&) = delete;

    ~CompactStateVector() {
        clear();
    }

    const CompactStateLayout& layout() const {
        return _layout;
    }

    /**
     * Returns the live entry whose key equals 'key' under 'eq', if present, or adds a new live
     * entry holding an owned copy of 'key' and newly constructed states. Returns true if a new
     * entry was inserted. Reuses the storage of erased entries if any is available. If this
     * throws, the live entries are unchanged.
     */
    std::pair<iterator, bool> findOrInsert(const value::MaterializedRow& key,
                                           const value::MaterializedRowEq& eq);

    /**
     * Erases the live entries in [first, last) and moves the live entries after them forward, as
     * std::vector::erase does. The erased entries have their states destroyed and key values
     * freed, but their key rows and buffers are kept for later findOrInsert() calls. Invalidates
     * iterators at or after 'first'.
     */
    void erase(iterator first, iterator last);

    iterator begin() {
        return _entries.begin();
    }

    iterator end() {
        return _entries.begin() + _size;
    }

    /** The number of live entries (may be smaller than the total size of the vector) */
    size_t size() const {
        return _size;
    }

    /**
     * Removes every entry, freeing all key rows and accumulator buffers.
     */
    void clear();

private:
    const CompactStateLayout _layout;
    // Entries [0, _size) are live and hold constructed states. The rest are unused: their states
    // are destroyed, and their key rows and buffers (which may be null) are reused by later inserts
    Vector _entries;
    size_t _size = 0;
};

}  // namespace mongo::sbe
