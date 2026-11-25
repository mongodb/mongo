// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/db/exec/sbe/stages/compact_hash_agg_state.h"
#include "mongo/db/exec/sbe/values/row.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mongo::sbe {
namespace {

struct Counts {
    int live() const {
        return constructed - destroyed;
    }

    int constructed = 0;
    int destroyed = 0;
    int misaligned = 0;
};

Counts counts;
std::function<void()> onConstruct;

template <size_t align, size_t size = align>
struct alignas(align) Counted {
    Counted() {
        if (onConstruct) {
            onConstruct();
        }
        ++counts.constructed;
        if (reinterpret_cast<uintptr_t>(this) % align != 0) {
            ++counts.misaligned;
        }
    }
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
    ~Counted() {
        ++counts.destroyed;
    }
    std::byte bytes[size];
};

template <size_t align, size_t size = align>
struct alignas(align) Plain {
    std::byte bytes[size];
};

struct Defaults {
    int64_t count = 7;
    double total = 1.5;
};

class CompactHashAggStateTest : public unittest::Test {
protected:
    void setUp() override {
        counts = {};
    }

    void tearDown() override {
        onConstruct = nullptr;
    }

    /**
     * Makes the Counted constructor throw after 'n' more constructions succeed. Later
     * constructions succeed.
     */
    static void failConstructionAfter(int n) {
        onConstruct = [n, constructed = 0]() mutable {
            uassert(ErrorCodes::InternalError, "constructor failed", constructed++ != n);
        };
    }

    static value::MaterializedRow key(std::string_view text) {
        value::MaterializedRow row{1};
        row.reset(0, value::TagValueOwned::fromRaw(value::makeNewString(text)));
        return row;
    }

    static std::string keyText(const value::MaterializedRow& row) {
        auto view = row.getViewOfValue(0);
        return std::string{value::getStringView(view.tag, view.value)};
    }

    static int32_t keyInt(const value::MaterializedRow& row) {
        return value::bitcastTo<int32_t>(row.getViewOfValue(0).value);
    }

    static value::MaterializedRow key(int32_t number) {
        value::MaterializedRow row{1};
        row.reset(0, value::TagValueView::numberInt32(number));
        return row;
    }

    const value::MaterializedRowEq eq;
};

TEST_F(CompactHashAggStateTest, LayoutPadsEachStateToItsOwnAlignment) {
    using Bytes3 = Plain<1, 3>;
    using Bytes4 = Plain<4, 4>;
    CompactStateLayout layout;
    ASSERT_EQ(layout.add<Bytes3>().offset(), 0);
    ASSERT_EQ(layout.add<Bytes3>().offset(), 3);
    ASSERT_EQ(layout.add<Bytes4>().offset(), 8);
    ASSERT_EQ(layout.add<Plain<8>>().offset(), 16);
    ASSERT_EQ(layout.size(), 24);
    ASSERT_EQ(layout.alignment(), 8);
    ASSERT_TRUE(layout.triviallyDestructible());
}

TEST_F(CompactHashAggStateTest, TableAlignsStatesBeyondTheDefaultNewAlignment) {
    static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ < 32);
    CompactStateLayout layout;
    layout.add<Counted<1>>();
    ASSERT_EQ(layout.add<Counted<32>>().offset(), 32);
    ASSERT_EQ(layout.size(), 64);
    ASSERT_EQ(layout.alignment(), 32);
    {
        CompactStateTable table{std::move(layout)};
        for (int32_t number = 0; number < 16; ++number) {
            std::byte* buffer = table.findOrInsert(key(number))->second;
            ASSERT_EQ(reinterpret_cast<uintptr_t>(buffer) % 32, 0);
        }
    }
    ASSERT_EQ(counts.misaligned, 0);
    ASSERT_EQ(counts.live(), 0);
}

TEST_F(CompactHashAggStateTest, TableConstructsAlignedStates) {
    CompactStateLayout layout;
    layout.add<Counted<1>>();
    layout.add<Counted<4>>();
    auto defaults = layout.add<Defaults>();
    static_assert(std::is_same_v<decltype(defaults)::value_type, Defaults>);
    layout.add<Counted<8>>();

    CompactStateTable table{std::move(layout)};
    ASSERT_FALSE(table.layout().triviallyDestructible());
    std::byte* buffer = table.findOrInsert(key(1))->second;
    ASSERT_EQ(counts.live(), 3);
    ASSERT_EQ(counts.misaligned, 0);
    ASSERT_EQ(defaults(buffer).count, 7);
    ASSERT_EQ(defaults(buffer).total, 1.5);

    const std::byte* constBuffer = buffer;
    static_assert(std::is_same_v<decltype(defaults(constBuffer)), const Defaults&>);
    ASSERT_EQ(&defaults(constBuffer), &defaults(buffer));

    table.clear();
    ASSERT_EQ(counts.live(), 0);
}

TEST_F(CompactHashAggStateTest, EmptyLayoutInsertsEmptyStates) {
    CompactStateLayout layout;
    ASSERT_EQ(layout.size(), 0);
    CompactStateTable table{std::move(layout)};
    ASSERT_EQ(table.findOrInsert(key(1))->second, nullptr);
}

TEST_F(CompactHashAggStateTest, TableDestroysBuiltStatesWhenConstructorThrows) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    layout.add<Counted<8>>();
    CompactStateTable table{std::move(layout)};

    failConstructionAfter(1);
    ASSERT_THROWS_CODE(table.findOrInsert(key(1)), DBException, ErrorCodes::InternalError);
    ASSERT_EQ(counts.live(), 0);
    ASSERT_TRUE(table.empty());
}

TEST_F(CompactHashAggStateTest, TableDestroysBuiltStatesAmongTrivialOnesWhenConstructorThrows) {
    CompactStateLayout layout;
    layout.add<Plain<8>>();
    layout.add<Counted<8>>();
    layout.add<Plain<8>>();
    layout.add<Counted<8>>();
    layout.add<Counted<8>>();
    CompactStateTable table{std::move(layout)};

    failConstructionAfter(2);
    ASSERT_THROWS_CODE(table.findOrInsert(key(1)), DBException, ErrorCodes::InternalError);
    ASSERT_EQ(counts.live(), 0);
    ASSERT_TRUE(table.empty());
}

TEST_F(CompactHashAggStateTest, TableConstructsOnInsertAndDestroysOnClear) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    {
        CompactStateTable table{std::move(layout)};
        for (int32_t number : {1, 2, 1, 3, 2}) {
            table.findOrInsert(key(number));
        }
        ASSERT_EQ(table.size(), 3);
        ASSERT_EQ(counts.live(), 3);

        table.clear();
        ASSERT_TRUE(table.empty());
        ASSERT_EQ(counts.live(), 0);

        table.findOrInsert(key(4));
        table.findOrInsert(key(5));
        ASSERT_EQ(counts.live(), 2);
    }
    ASSERT_EQ(counts.live(), 0);
}

TEST_F(CompactHashAggStateTest, TableDestroysEachStateOnceAcrossRehashes) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    {
        CompactStateTable table{std::move(layout)};
        for (int32_t number = 0; number < 1000; ++number) {
            table.findOrInsert(key(number));
        }
        ASSERT_EQ(counts.live(), 1000);
    }
    ASSERT_EQ(counts.live(), 0);
}

TEST_F(CompactHashAggStateTest, TableFindOrInsertReturnsTheSameStates) {
    CompactStateLayout layout;
    auto position = layout.add<Defaults>();
    CompactStateTable table{std::move(layout)};

    position(table.findOrInsert(key(1))->second).count = 42;
    table.findOrInsert(key(2));
    auto it = table.findOrInsert(key(1));
    ASSERT_EQ(position(it->second).count, 42);
    ASSERT_EQ(value::bitcastTo<int32_t>(it->first.getViewOfValue(0).value), 1);
}

TEST_F(CompactHashAggStateTest, TableErasesEntryWhenConstructorThrows) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    CompactStateTable table{std::move(layout)};
    table.findOrInsert(key(1));

    failConstructionAfter(0);
    ASSERT_THROWS_CODE(table.findOrInsert(key(2)), DBException, ErrorCodes::InternalError);
    ASSERT_EQ(table.size(), 1);
    ASSERT_EQ(counts.live(), 1);

    table.findOrInsert(key(2));
    ASSERT_EQ(table.size(), 2);
}

TEST_F(CompactHashAggStateTest, LayoutHeapSizeCountsItsEntries) {
    ASSERT_EQ(CompactStateLayout{}.heapSize(), 0);
    CompactStateLayout layout;
    layout.add<Plain<8>>();
    layout.add<Counted<8>>();
    ASSERT_GT(layout.heapSize(), 0);
}

TEST_F(CompactHashAggStateTest, TableOwnsItsKeys) {
    CompactStateLayout layout;
    auto position = layout.add<Defaults>();
    CompactStateTable table{std::move(layout)};
    std::string text(100, 'k');
    {
        auto original = value::TagValueOwned::fromRaw(value::makeNewString(text));
        value::MaterializedRow borrowed{1};
        borrowed.reset(0, original.view());
        auto it = table.findOrInsert(borrowed);
        ASSERT_NE(it->first.getViewOfValue(0).value, original.value());
        position(it->second).count = 42;
    }
    auto it = table.findOrInsert(key(text));
    ASSERT_EQ(table.size(), 1);
    ASSERT_EQ(position(it->second).count, 42);
    ASSERT_EQ(keyText(it->first), text);
}

TEST_F(CompactHashAggStateTest, TableMatchesKeysWithTheCollator) {
    CompactStateLayout foldedLayout;
    foldedLayout.add<Defaults>();
    CompactStateLayout exactLayout;
    exactLayout.add<Defaults>();
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    CompactStateTable folded{std::move(foldedLayout),
                             value::MaterializedRowHasher(&collator),
                             value::MaterializedRowEq(&collator)};
    CompactStateTable exact{std::move(exactLayout)};
    for (std::string_view text : {"Apple", "apple"}) {
        folded.findOrInsert(key(text));
        exact.findOrInsert(key(text));
    }
    ASSERT_EQ(folded.size(), 1);
    ASSERT_EQ(keyText(folded.begin()->first), "Apple");
    ASSERT_EQ(exact.size(), 2);
}

TEST_F(CompactHashAggStateTest, VectorConstructsAlignedStatesAndKeepsBuffersStable) {
    CompactStateLayout layout;
    layout.add<Counted<1>>();
    layout.add<Counted<32>>();
    auto defaults = layout.add<Defaults>();
    {
        CompactStateVector groups{std::move(layout)};
        ASSERT_EQ(groups.size(), 0);
        constexpr size_t capacity = CompactStateVector::kInlineCapacity;
        auto [first, inserted] = groups.findOrInsert(key(0), eq);
        ASSERT_TRUE(inserted);
        const auto* firstEntry = &*first;
        auto* firstStates = first->second;
        defaults(firstStates).count = 42;
        // Fill the inline capacity without relocating any state objects.
        for (int32_t i = 1; i < static_cast<int32_t>(capacity); ++i) {
            ASSERT_TRUE(groups.findOrInsert(key(i), eq).second);
        }
        ASSERT_EQ(groups.size(), capacity);
        // Filling the inline capacity did not relocate the entries.
        ASSERT_EQ(&*groups.begin(), firstEntry);
        auto [found, insertedAgain] = groups.findOrInsert(key(0), eq);
        ASSERT_FALSE(insertedAgain);
        ASSERT_EQ(found, groups.begin());
        ASSERT_EQ(found->second, firstStates);
        ASSERT_EQ(defaults(firstStates).count, 42);
        auto& last = groups.begin()[capacity - 1];
        ASSERT_EQ(keyInt(last.first), static_cast<int32_t>(capacity - 1));
        ASSERT_EQ(defaults(last.second).count, 7);
        ASSERT_EQ(counts.live(), 2 * static_cast<int>(capacity));
        ASSERT_EQ(counts.misaligned, 0);
    }
    ASSERT_EQ(counts.live(), 0);
}

TEST_F(CompactHashAggStateTest, VectorOwnsItsKeys) {
    CompactStateLayout layout;
    layout.add<Defaults>();
    CompactStateVector groups{std::move(layout)};
    // The first key is appended, and the second reuses the erased entry's key row.
    for (char c : {'a', 'r'}) {
        std::string text(100, c);
        {
            auto original = value::TagValueOwned::fromRaw(value::makeNewString(text));
            value::MaterializedRow borrowed{1};
            borrowed.reset(0, original.view());
            auto it = groups.findOrInsert(borrowed, eq).first;
            ASSERT_NE(it->first.getViewOfValue(0).value, original.value());
        }
        ASSERT_EQ(keyText(groups.begin()->first), text);
        groups.erase(groups.begin(), groups.end());
    }
}

TEST_F(CompactHashAggStateTest, VectorMatchesKeysWithTheKeyEq) {
    CompactStateLayout foldedLayout;
    foldedLayout.add<Defaults>();
    CompactStateLayout exactLayout;
    exactLayout.add<Defaults>();
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    const value::MaterializedRowEq foldedEq(&collator);
    CompactStateVector folded{std::move(foldedLayout)};
    CompactStateVector exact{std::move(exactLayout)};
    for (std::string_view text : {"Apple", "apple"}) {
        folded.findOrInsert(key(text), foldedEq);
        exact.findOrInsert(key(text), eq);
    }
    ASSERT_EQ(folded.size(), 1);
    ASSERT_EQ(keyText(folded.begin()->first), "Apple");
    ASSERT_EQ(exact.size(), 2);
}

TEST_F(CompactHashAggStateTest, VectorReusesErasedEntriesAndReconstructsTheirStates) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    auto defaults = layout.add<Defaults>();
    CompactStateVector groups{std::move(layout)};
    auto* buffer = groups.findOrInsert(key(0), eq).first->second;
    for (int32_t i = 1; i <= 10; ++i) {
        defaults(buffer).count = 42;
        defaults(buffer).total = 99;
        groups.erase(groups.begin(), groups.end());
        ASSERT_EQ(groups.size(), 0);
        ASSERT_EQ(counts.live(), 0);
        auto [it, inserted] = groups.findOrInsert(key(i), eq);
        ASSERT_TRUE(inserted);
        ASSERT_EQ(it->second, buffer);
        ASSERT_EQ(keyInt(it->first), i);
        ASSERT_EQ(defaults(buffer).count, 7);
        ASSERT_EQ(defaults(buffer).total, 1.5);
        ASSERT_EQ(counts.live(), 1);
    }
    ASSERT_EQ(counts.constructed, 11);
    ASSERT_EQ(counts.destroyed, 10);
    // An erased key is not found again.
    groups.erase(groups.begin(), groups.end());
    ASSERT_TRUE(groups.findOrInsert(key(10), eq).second);
}

TEST_F(CompactHashAggStateTest, VectorEraseReleasesOwnedPayloads) {
    struct State {
        std::shared_ptr<int> payload;
    };
    CompactStateLayout layout;
    auto position = layout.add<State>();
    CompactStateVector groups{std::move(layout)};
    auto payload = std::make_shared<int>(42);
    position(groups.findOrInsert(key(0), eq).first->second).payload = payload;
    ASSERT_EQ(payload.use_count(), 2);
    groups.erase(groups.begin(), groups.end());
    ASSERT_EQ(payload.use_count(), 1);
    auto it = groups.findOrInsert(key(1), eq).first;
    ASSERT_EQ(payload.use_count(), 1);
    ASSERT_FALSE(position(it->second).payload);
}

TEST_F(CompactHashAggStateTest, VectorEraseReleasesKeyValuesButKeepsKeyRows) {
    CompactStateLayout layout;
    layout.add<Defaults>();
    CompactStateVector groups{std::move(layout)};
    auto erasedEntry = groups.findOrInsert(key(std::string(100, 'k')), eq).first;
    groups.erase(groups.begin(), groups.end());
    // The erased entry is still stored past end(), with a key row of the same width but no
    // values.
    ASSERT_EQ(erasedEntry->first.size(), 1);
    ASSERT_EQ(erasedEntry->first.getViewOfValue(0).tag, value::TypeTags::Nothing);
    auto [it, inserted] = groups.findOrInsert(key(std::string(100, 'n')), eq);
    ASSERT_TRUE(inserted);
    ASSERT_EQ(it, erasedEntry);
    ASSERT_EQ(keyText(it->first), std::string(100, 'n'));
}

TEST_F(CompactHashAggStateTest, VectorEraseMovesLaterEntriesForwardWithTheirStates) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    auto defaults = layout.add<Defaults>();
    CompactStateVector groups{std::move(layout)};
    auto* first = groups.findOrInsert(key("first"), eq).first->second;
    auto* second = groups.findOrInsert(key("second"), eq).first->second;
    auto [last, inserted] = groups.findOrInsert(key("last"), eq);
    auto* lastStates = last->second;
    defaults(lastStates).count = 42;

    groups.erase(groups.begin(), last);
    ASSERT_EQ(groups.size(), 1);
    ASSERT_EQ(keyText(groups.begin()->first), "last");
    ASSERT_EQ(groups.begin()->second, lastStates);
    ASSERT_EQ(defaults(lastStates).count, 42);
    ASSERT_EQ(counts.live(), 1);
    // Lookups follow the moved entry.
    auto [found, insertedAgain] = groups.findOrInsert(key("last"), eq);
    ASSERT_FALSE(insertedAgain);
    ASSERT_EQ(found, groups.begin());
    // The erased entries' buffers are reused by the next inserts.
    auto* reused1 = groups.findOrInsert(key("reused1"), eq).first->second;
    auto* reused2 = groups.findOrInsert(key("reused2"), eq).first->second;
    ASSERT_TRUE((reused1 == first && reused2 == second) || (reused1 == second && reused2 == first));
    ASSERT_EQ(counts.live(), 3);
}

TEST_F(CompactHashAggStateTest, VectorEraseFromMiddleKeepsOrder) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    CompactStateVector groups{std::move(layout)};
    for (int32_t i = 0; i < 5; ++i) {
        groups.findOrInsert(key(i), eq);
    }
    groups.erase(groups.begin() + 1, groups.begin() + 3);
    ASSERT_EQ(groups.size(), 3);
    ASSERT_EQ(keyInt(groups.begin()[0].first), 0);
    ASSERT_EQ(keyInt(groups.begin()[1].first), 3);
    ASSERT_EQ(keyInt(groups.begin()[2].first), 4);
    ASSERT_EQ(counts.live(), 3);
    ASSERT_FALSE(groups.findOrInsert(key(4), eq).second);
    ASSERT_TRUE(groups.findOrInsert(key(1), eq).second);
}

TEST_F(CompactHashAggStateTest, VectorEraseKeepsEntriesBeforeFirst) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    auto defaults = layout.add<Defaults>();
    CompactStateVector groups{std::move(layout)};
    auto* kept = groups.findOrInsert(key("kept"), eq).first->second;
    auto* erased1 = groups.findOrInsert(key("erased1"), eq).first->second;
    auto* erased2 = groups.findOrInsert(key("erased2"), eq).first->second;
    defaults(kept).count = 42;

    // Erasing an empty range erases nothing.
    groups.erase(groups.end(), groups.end());
    ASSERT_EQ(groups.size(), 3);
    ASSERT_EQ(counts.live(), 3);

    groups.erase(std::next(groups.begin()), groups.end());
    ASSERT_EQ(groups.size(), 1);
    auto [found, inserted] = groups.findOrInsert(key("kept"), eq);
    ASSERT_FALSE(inserted);
    ASSERT_EQ(found->second, kept);
    ASSERT_EQ(defaults(kept).count, 42);
    // Only the kept entry's states remain.
    ASSERT_EQ(counts.live(), 1);

    // The next groups reuse the erased entries instead of allocating.
    auto* reused1 = groups.findOrInsert(key("reused1"), eq).first->second;
    auto* reused2 = groups.findOrInsert(key("reused2"), eq).first->second;
    ASSERT_EQ(reused1, erased1);
    ASSERT_EQ(reused2, erased2);
    ASSERT_EQ(counts.live(), 3);
}

TEST_F(CompactHashAggStateTest, VectorSupportsEmptyLayouts) {
    CompactStateVector groups{CompactStateLayout{}};
    ASSERT_EQ(groups.findOrInsert(key(0), eq).first->second, nullptr);
    groups.findOrInsert(key(1), eq);
    ASSERT_EQ(groups.size(), 2);
    groups.erase(groups.begin(), std::next(groups.begin()));
    ASSERT_EQ(groups.size(), 1);
    ASSERT_EQ(keyInt(groups.begin()->first), 1);
    auto it = groups.findOrInsert(key(2), eq).first;
    ASSERT_EQ(keyInt(it->first), 2);
    ASSERT_EQ(it->second, nullptr);
    groups.clear();
    ASSERT_EQ(groups.size(), 0);
}

TEST_F(CompactHashAggStateTest, VectorCleansUpFailedAppend) {
    CompactStateLayout layout;
    layout.add<Counted<8>>();
    layout.add<Counted<8>>();
    CompactStateVector groups{std::move(layout)};
    auto* first = groups.findOrInsert(key("first"), eq).first->second;
    failConstructionAfter(1);
    ASSERT_THROWS_CODE(
        groups.findOrInsert(key("second"), eq), DBException, ErrorCodes::InternalError);
    ASSERT_EQ(groups.size(), 1);
    ASSERT_EQ(groups.begin()->second, first);
    ASSERT_EQ(keyText(groups.begin()->first), "first");
    ASSERT_EQ(counts.live(), 2);
    // The unused entry released the key values it had copied.
    ASSERT_EQ(groups.end()->first.getViewOfValue(0).tag, value::TypeTags::Nothing);
    ASSERT_EQ(groups.findOrInsert(key("second"), eq).first, std::next(groups.begin()));
    ASSERT_EQ(groups.size(), 2);
    ASSERT_EQ(counts.live(), 4);
}

TEST_F(CompactHashAggStateTest, VectorFailedReuseKeepsItsBufferAndClearDestroysStatesOnce) {
    CompactStateLayout layout;
    layout.add<Plain<8>>();
    layout.add<Counted<8>>();
    layout.add<Plain<8>>();
    layout.add<Counted<8>>();
    CompactStateVector groups{std::move(layout)};
    auto* kept = groups.findOrInsert(key(0), eq).first->second;
    auto erasedEntry = groups.findOrInsert(key(1), eq).first;
    auto* erasedBuffer = erasedEntry->second;
    groups.erase(std::next(groups.begin()), groups.end());
    ASSERT_EQ(counts.live(), 2);
    failConstructionAfter(1);
    ASSERT_THROWS_CODE(groups.findOrInsert(key(2), eq), DBException, ErrorCodes::InternalError);
    // The failed reuse built and destroyed one state, and the live entry is unchanged.
    ASSERT_EQ(groups.size(), 1);
    ASSERT_EQ(groups.begin()->second, kept);
    ASSERT_EQ(counts.live(), 2);
    // The failed key's values were released, and the next insert reuses the same buffer.
    ASSERT_EQ(erasedEntry->first.getViewOfValue(0).tag, value::TypeTags::Nothing);
    auto it = groups.findOrInsert(key(3), eq).first;
    ASSERT_EQ(keyInt(it->first), 3);
    ASSERT_EQ(it->second, erasedBuffer);
    ASSERT_EQ(counts.live(), 4);
    groups.clear();
    ASSERT_EQ(groups.size(), 0);
    ASSERT_EQ(counts.live(), 0);
    ASSERT_EQ(counts.constructed, counts.destroyed);
    // Clearing again is a no-op, and the vector can be reused afterwards.
    groups.clear();
    ASSERT_EQ(keyInt(groups.findOrInsert(key(4), eq).first->first), 4);
    ASSERT_EQ(counts.live(), 2);
}

}  // namespace
}  // namespace mongo::sbe
