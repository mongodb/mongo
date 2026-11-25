// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/compact_hash_agg_state.h"

#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <new>
#include <utility>

namespace mongo::sbe {

/**
 * Destroys every accumulator state and frees the buffer while the buffer is not yet in a
 * CompactStateTable.
 */
struct CompactStateLayout::Deleter {
    void operator()(std::byte* buffer) const {
        layout->destroy(buffer);
    }

    const CompactStateLayout* layout;
};

CompactStateLayout::OwnedStates CompactStateLayout::create() const {
    auto buffer = allocate();
    ScopeGuard freeBuffer([&] { deallocate(buffer); });
    construct(buffer);
    freeBuffer.dismiss();
    return OwnedStates{buffer, Deleter{this}};
}

std::byte* CompactStateLayout::allocate() const {
    // Don't allocate a buffer when there are no accumulators.
    if (_size == 0) {
        return nullptr;
    }
    return static_cast<std::byte*>(::operator new(_size, std::align_val_t{_alignment}));
}

void CompactStateLayout::deallocate(std::byte* buffer) const {
    if (buffer) {
        ::operator delete(buffer, _size, std::align_val_t{_alignment});
    }
}

void CompactStateLayout::construct(std::byte* buffer) const {
    // Constructing the byte buffer calls constructors for each accumulator state in the $group. If
    // one of those constructors throws an exception, we need to clean up the already-constructed
    // states before it. 'built' tracks how many states have been constructed so far.
    size_t built = 0;
    ScopeGuard destroyBuilt([&] { destroyStates(buffer, built); });
    for (const Entry& entry : _entries) {
        entry.construct(buffer);
        ++built;
    }
    destroyBuilt.dismiss();
}

void CompactStateLayout::destroyStates(std::byte* buffer, size_t built) const {
    if (!_triviallyDestructible) {
        for (size_t i = built; i-- > 0;) {
            _entries[i].destroy(buffer);
        }
    }
}

CompactStateTable::iterator CompactStateTable::findOrInsert(const value::MaterializedRow& key) {
    if (iterator it = _map.find(key); it != _map.end()) {
        return it;
    }
    value::MaterializedRow keyCopy(key);
    keyCopy.makeOwned();
    CompactStateLayout::OwnedStates states = _layout.create();
    iterator it = _map.emplace(std::move(keyCopy), states.get()).first;
    (void)states.release();
    return it;
}

void CompactStateTable::clear() {
    for (auto&& [_, buffer] : _map) {
        _layout.destroy(buffer);
    }
    _map.clear();
}

std::pair<CompactStateVector::iterator, bool> CompactStateVector::findOrInsert(
    const value::MaterializedRow& key, const value::MaterializedRowEq& eq) {
    if (auto it =
            std::find_if(begin(), end(), [&](const Entry& entry) { return eq(entry.first, key); });
        it != end()) {
        return {it, false};
    }

    // Fill the first unused entry, adding one if there is none. If anything below throws, the entry
    // stays unused with its key values released, so lookups never compare its key.
    if (_size == _entries.size()) {
        _entries.emplace_back(value::MaterializedRow{key.size()}, nullptr);
    }
    auto& [entryKey, buffer] = _entries[_size];
    tassert(13865604, "Expected reused key to be the correct size", entryKey.size() == key.size());
    for (size_t i = 0; i < key.size(); ++i) {
        tassert(13865605,
                "Expected an unused entry's key values to be released",
                entryKey.getViewOfValue(i).tag == value::TypeTags::Nothing);
    }
    ScopeGuard releaseKey([&] {
        for (size_t i = 0; i < entryKey.size(); ++i) {
            entryKey.reset(i, value::TagValueView::nothing());
        }
    });
    for (size_t i = 0; i < key.size(); ++i) {
        entryKey.reset(i, key.getViewOfValue(i).copy());
    }
    if (!buffer) {
        buffer = _layout.allocate();
    }
    _layout.construct(buffer);
    releaseKey.dismiss();
    return {_entries.begin() + _size++, true};
}

void CompactStateVector::erase(iterator first, iterator last) {
    auto erased = std::rotate(first, last, end());
    for (auto it = erased; it != end(); ++it) {
        auto& [key, buffer] = *it;
        _layout.destroyStates(buffer);
        for (size_t i = 0; i < key.size(); ++i) {
            key.reset(i, value::TagValueView::nothing());
        }
    }
    _size = erased - begin();
}

void CompactStateVector::clear() {
    erase(begin(), end());
    for (auto&& [_, buffer] : _entries) {
        _layout.deallocate(buffer);
    }
    _entries.clear();
}

}  // namespace mongo::sbe
