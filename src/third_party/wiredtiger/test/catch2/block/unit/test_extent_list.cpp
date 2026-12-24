/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

/*
 * block_ext.c: [extent_list] Test extent list search functions: __block_off_srch_last,
 * __block_off_srch, __block_first_srch, and __block_size_srch.
 */

#include <algorithm>
#include <memory>
#include <random>
#include <vector>

#include <catch2/catch.hpp>

#include "block/utils_extlist.h"
#include "wt_internal.h"
#include "wrappers/mock_session.h"

using namespace utils;

struct ExtentWrapper {
    ExtentWrapper(WT_EXT *raw) : _raw(raw) {}

    ~ExtentWrapper()
    {
        free(_raw);
    }

    WT_EXT *_raw;
};

struct ExtentListWrapper {
    /*
     * Unfortunately, some functions need raw 2D pointers, but that's not compatible with automatic
     * memory management. _list is only for allocation bookkeeping - _raw_list can be rearranged
     * however.
     */
    std::vector<std::unique_ptr<ExtentWrapper>> _list;
    std::vector<WT_EXT *> _raw_list;
};

struct SizeWrapper {
    SizeWrapper(WT_SIZE *raw) : _raw(raw) {}

    ~SizeWrapper()
    {
        free(_raw);
    }

    WT_SIZE *_raw;
};

struct SizeListWrapper {
    /*
     * Unfortunately, some functions need raw 2D pointers, but that's not compatible with automatic
     * memory management. _list is only for allocation bookkeeping - _raw_list can be rearranged
     * however since it doesn't own any data.
     */
    std::vector<std::unique_ptr<SizeWrapper>> _list;
    std::vector<WT_SIZE *> _raw_list;
};

static std::unique_ptr<ExtentWrapper>
create_new_ext()
{
    /*
     * Manually alloc enough extra space for the zero-length array to encode two skip lists.
     */
    auto sz = sizeof(WT_EXT) + 2 * WT_SKIP_MAXDEPTH * sizeof(WT_EXT *);

    auto raw = (WT_EXT *)malloc(sz);
    memset(raw, 0, sz);

    return std::make_unique<ExtentWrapper>(raw);
}

static std::unique_ptr<SizeWrapper>
create_new_sz()
{
    auto raw = (WT_SIZE *)malloc(sizeof(WT_SIZE));
    memset(raw, 0, sizeof(WT_SIZE));

    return std::make_unique<SizeWrapper>(raw);
}

/*
 * Creates a sane-looking "default" extent list suitable for testing:
 * L0: 1 -> 2 -> 3 -> X
 * L1: 2 -> 3 -> X
 * L2: 3 -> X
 * L3: X
 * ...
 * L9: X
 */
static void
create_default_test_extent_list(ExtentListWrapper &wrapper)
{
    auto &head = wrapper._list;
    for (int i = 0; i < 3; i++)
        head.push_back(create_new_ext());

    auto first = head[0]->_raw;
    auto second = head[1]->_raw;
    auto third = head[2]->_raw;
    first->next[0] = second;
    first->next[1] = third;
    second->next[0] = third;

    auto &raw = wrapper._raw_list;
    raw.push_back(first);
    raw.push_back(second);
    raw.push_back(third);
    for (int i = 3; i < WT_SKIP_MAXDEPTH; i++)
        raw.push_back(nullptr);
}

// As above, but for a size list.
static void
create_default_test_size_list(SizeListWrapper &wrapper)
{
    auto &head = wrapper._list;
    for (int i = 0; i < 3; i++)
        head.push_back(create_new_sz());

    auto first = head[0]->_raw;
    auto second = head[1]->_raw;
    auto third = head[2]->_raw;
    first->next[0] = second;
    first->next[1] = third;
    second->next[0] = third;

    auto &raw = wrapper._raw_list;
    raw.push_back(first);
    raw.push_back(second);
    raw.push_back(third);
    for (int i = 3; i < WT_SKIP_MAXDEPTH; i++)
        raw.push_back(nullptr);
}

TEST_CASE("Extent Lists: block_off_srch_last", "[extent_list]")
{
    std::vector<WT_EXT **> stack(WT_SKIP_MAXDEPTH, nullptr);

    SECTION("empty list has empty final element")
    {
        std::vector<WT_EXT *> head(WT_SKIP_MAXDEPTH, nullptr);

        verify_empty_extent_list(&head[0], &stack[0]);
    }

    SECTION("list with one element has non-empty final element")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        auto first = create_new_ext();
        head.push_back(first->_raw);
        for (int i = 1; i < WT_SKIP_MAXDEPTH; i++)
            head.push_back(nullptr);

        REQUIRE(__ut_block_off_srch_last(&head[0], &stack[0]) == head[0]);
    }

    SECTION("list with identical skip entries returns identical stack entries")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        auto first = create_new_ext();
        for (int i = 0; i < WT_SKIP_MAXDEPTH; i++)
            head.push_back(first->_raw);

        WT_IGNORE_RET(__ut_block_off_srch_last(&head[0], &stack[0]));

        for (int i = 0; i < WT_SKIP_MAXDEPTH; i++) {
            REQUIRE(stack[i] == &head[i]->next[i]);
        }
    }

    SECTION("list with differing skip entries returns differing stack entries")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        create_default_test_extent_list(wrapper);

        WT_IGNORE_RET(__ut_block_off_srch_last(&head[0], &stack[0]));

        REQUIRE(stack[0] == &head[2]->next[0]);
        REQUIRE(stack[1] == &head[2]->next[1]);
        REQUIRE(stack[2] == &head[2]->next[2]);
        for (int i = 3; i < WT_SKIP_MAXDEPTH; i++) {
            REQUIRE(stack[i] == &head[i]);
        }
    }

    SECTION("list with differing skip entries returns final entry")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        auto first = create_new_ext();
        auto second = create_new_ext();
        first->_raw->next[0] = second->_raw;

        head.push_back(first->_raw);
        for (int i = 1; i < WT_SKIP_MAXDEPTH; i++)
            head.push_back(second->_raw);

        REQUIRE(__ut_block_off_srch_last(&head[0], &stack[0]) == second->_raw);
    }
}

TEST_CASE("Extent Lists: block_off_srch", "[extent_list]")
{
    std::vector<WT_EXT **> stack(WT_SKIP_MAXDEPTH, nullptr);

    SECTION("can't find offset in empty list")
    {
        std::vector<WT_EXT *> head(WT_SKIP_MAXDEPTH, nullptr);

        __ut_block_off_srch(&head[0], 0, &stack[0], false);

        for (int i = 0; i < WT_SKIP_MAXDEPTH; i++)
            REQUIRE(stack[i] == &head[i]);
    }

    SECTION("exact offset match returns matching list element")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        create_default_test_extent_list(wrapper);

        head[0]->off = 1;
        head[1]->off = 2;
        head[2]->off = 3;

        __ut_block_off_srch(&head[0], 2, &stack[0], false);

        /*
         * For each level of the extent list, if the searched-for element was visible, we should
         * point to it. otherwise, we should point to the next-largest item.
         */
        REQUIRE((*stack[0])->off == 2);
        REQUIRE((*stack[1])->off == 2);
        REQUIRE((*stack[2])->off == 3);
    }

    SECTION("search for item larger than maximum in list returns end of list")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        create_default_test_extent_list(wrapper);

        head[0]->off = 1;
        head[1]->off = 2;
        head[2]->off = 3;

        __ut_block_off_srch(&head[0], 4, &stack[0], false);

        REQUIRE(stack[0] == &head[2]->next[0]);
        REQUIRE(stack[1] == &head[2]->next[1]);
        REQUIRE(stack[2] == &head[2]->next[2]);
        for (int i = 3; i < WT_SKIP_MAXDEPTH; i++)
            REQUIRE(stack[i] == &head[i]);
    }

    SECTION("respect skip offset")
    {
        auto wrapper = ExtentListWrapper();
        auto &head = wrapper._raw_list;

        create_default_test_extent_list(wrapper);

        head[0]->next[0] = nullptr;
        head[1]->next[1] = nullptr;
        head[2]->next[0] = nullptr;

        const int depth = 10;
        head[0]->next[0 + depth] = head[1];
        head[1]->next[1 + depth] = head[2];
        head[2]->next[0 + depth] = head[2];

        head[0]->off = 1;
        head[0]->depth = depth;
        head[1]->off = 2;
        head[1]->depth = depth;
        head[2]->off = 3;
        head[2]->depth = depth;

        __ut_block_off_srch(&head[0], 2, &stack[0], true);

        /*
         * For each level of the extent list, if the searched-for element was visible, we should
         * point to it. otherwise, we should point to the next-largest item.
         */
        REQUIRE((*stack[0])->off == 2);
        REQUIRE((*stack[1])->off == 2);
        REQUIRE((*stack[2])->off == 3);
    }
}

TEST_CASE("Extent Lists: block_first_srch", "[extent_list]")
{
    std::vector<WT_EXT **> stack(WT_SKIP_MAXDEPTH, nullptr);
    std::shared_ptr<mock_session> mock_session = mock_session::build_test_mock_session();
    WT_SESSION_IMPL *session = mock_session->get_wt_session_impl();

    /*
     * Build these lists with __ut_block_off_insert so the by-offset and by-size skiplists that
     * __block_first_srch reads are maintained together.
     *
     * Note that we're not checking stack contents here beyond the extent it resolves to, since
     * __block_first_srch delegates that work to __block_off_srch, which we're testing elsewhere.
     */
    auto insert = [&](WT_EXTLIST *extlist, const std::vector<off_size> &extents) {
        extlist->track_size = 1;
        for (const off_size &one : extents)
            REQUIRE(__ut_block_off_insert(session, extlist, one.off, one.size) == 0);
    };

    auto check_search_stats = [&](WT_EXTLIST &extlist, wt_off_t request, wt_off_t expected_off,
                                int searches, int64_t buckets_per_search) {
        WT_CONNECTION_IMPL *conn = S2C(session);
        const auto searches_before = WT_STAT_CONN_READ(conn->stats, block_first_srch_searches);
        const auto buckets_before = WT_STAT_CONN_READ(conn->stats, block_first_srch_buckets);
        for (int i = 0; i < searches; ++i) {
            const bool found = __ut_block_first_srch(session, &extlist, request, stack.data());
            REQUIRE(found == (expected_off != -1));
            if (found)
                REQUIRE((*stack[0])->off == expected_off);
        }
        const auto search_delta =
          WT_STAT_CONN_READ(conn->stats, block_first_srch_searches) - searches_before;
        const auto bucket_delta =
          WT_STAT_CONN_READ(conn->stats, block_first_srch_buckets) - buckets_before;
        REQUIRE(search_delta == searches);
        REQUIRE(bucket_delta == searches * buckets_per_search);
    };

    SECTION("empty list doesn't yield a chunk")
    {
        WT_EXTLIST extlist = {};
        extlist.track_size = 1;

        REQUIRE(__ut_block_first_srch(session, &extlist, 0, &stack[0]) == false);

        extlist_free(session, extlist);
    }

    SECTION("list with too-small chunks doesn't yield a larger chunk")
    {
        WT_EXTLIST extlist = {};
        insert(&extlist, {off_size(1, 1), off_size(3, 2), off_size(6, 3)});

        check_search_stats(extlist, 4, -1, 1, 0);

        extlist_free(session, extlist);
    }

    SECTION("find an appropriate chunk")
    {
        WT_EXTLIST extlist = {};
        insert(&extlist, {off_size(1, 10), off_size(12, 20), off_size(33, 30)});

        /* The head of the by-offset list is large enough; no size bucket is visited. */
        check_search_stats(extlist, 4, 1, 1, 0);

        extlist_free(session, extlist);
    }

    SECTION("skip chunks at the front of the file that are too small")
    {
        /*
         * This is the case the by-size lookup replaces: the lowest-offset extents cannot satisfy
         * the request, so the answer has to come from the size buckets.
         */
        WT_EXTLIST extlist = {};
        insert(&extlist, {off_size(1, 1), off_size(3, 1), off_size(5, 1), off_size(10, 8)});

        REQUIRE(__ut_block_first_srch(session, &extlist, 2, &stack[0]) == true);
        REQUIRE((*stack[0])->off == 10);

        extlist_free(session, extlist);
    }

    SECTION("lowest offset wins across several size buckets")
    {
        /*
         * The qualifying extents live in different buckets and the lowest offset is not in the
         * first one, so the search has to compare the head of every large-enough bucket.
         */
        WT_EXTLIST extlist = {};
        insert(&extlist, {off_size(1, 1), off_size(50, 4), off_size(20, 16), off_size(80, 8)});

        /* The extent at offset 20 is larger than the one at offset 50, but starts earlier. */
        REQUIRE(__ut_block_first_srch(session, &extlist, 4, &stack[0]) == true);
        REQUIRE((*stack[0])->off == 20);

        /* First-fit is not best-fit: a lower offset wins over an exact size match. */
        REQUIRE(__ut_block_first_srch(session, &extlist, 8, &stack[0]) == true);
        REQUIRE((*stack[0])->off == 20);

        extlist_free(session, extlist);
    }

    SECTION("a bucket head is the lowest offset of its size")
    {
        /*
         * Extents of the same size share a bucket and are sorted by offset. The search only looks
         * at each bucket's head, so inserting the higher offset first must not leave it as head.
         *
         * The lowest-offset extent is too small for the request, otherwise the search answers from
         * the head of the by-offset list without looking at the bucket.
         */
        WT_EXTLIST extlist = {};
        insert(&extlist, {off_size(1, 1), off_size(90, 8), off_size(2, 8)});

        REQUIRE(__ut_block_first_srch(session, &extlist, 8, &stack[0]) == true);
        REQUIRE((*stack[0])->off == 2);

        extlist_free(session, extlist);
    }

    SECTION("first-fit statistics count qualifying size buckets for a deep fit")
    {
        constexpr wt_off_t unit = 4096;
        constexpr int qualifying_sizes = 150, searches = 1000;
        constexpr wt_off_t request = qualifying_sizes * unit;

        for (const int list_size : {10000, 100000}) {
            INFO("list size: " << list_size);
            const int prefix = list_size * 9 / 10;
            std::vector<off_size> extents;
            extents.reserve(static_cast<size_t>(list_size));
            wt_off_t off = unit;
            for (int i = 0; i < list_size; ++i) {
                const int units = i < prefix ? 1 + i % (qualifying_sizes - 1) :
                                               qualifying_sizes + (i - prefix) % qualifying_sizes;
                extents.emplace_back(off, units * unit);
                off += (units + 1) * unit;
            }

            /* In offset order the old walk would skip the entire undersized prefix. */
            const auto fit = std::find_if(extents.begin(), extents.end(),
              [&](const off_size &one) { return one.size >= request; });
            REQUIRE(fit != extents.end());
            REQUIRE(fit - extents.begin() == prefix);

            WT_EXTLIST extlist = {};
            insert(&extlist, extents);
            check_search_stats(extlist, request, fit->off, searches, qualifying_sizes);
            extlist_free(session, extlist);
        }
    }

    SECTION("randomized lists match the lowest-offset first-fit result")
    {
        constexpr wt_off_t unit = 4096;
        std::uniform_int_distribution<int> size_units(1, 20);
        std::uniform_int_distribution<int> gap_units(1, 5);

        for (int iteration = 0; iteration < 10; ++iteration) {
            INFO("iteration " << iteration);
            std::mt19937 rng(99 + iteration);
            std::vector<off_size> extents;
            wt_off_t off = unit;
            for (int i = 0; i < 100; ++i) {
                wt_off_t size = size_units(rng) * unit;
                extents.emplace_back(off, size);
                off += size + gap_units(rng) * unit;
            }
            std::shuffle(extents.begin(), extents.end(), rng);

            WT_EXTLIST extlist = {};
            insert(&extlist, extents);
            for (int units = 1; units <= 21; ++units) {
                wt_off_t request = units * unit;
                wt_off_t expected = -1;
                INFO("request " << request);

                /* Compute the answer from the input, independently of either skiplist. */
                for (const off_size &one : extents)
                    if (one.size >= request && (expected == -1 || one.off < expected))
                        expected = one.off;

                REQUIRE(
                  __ut_block_first_srch(session, &extlist, request, &stack[0]) == (expected != -1));
                if (expected != -1) {
                    REQUIRE((*stack[0])->off == expected);
                    REQUIRE((*stack[0])->size >= request);
                }
            }
            extlist_free(session, extlist);
        }
    }
}

TEST_CASE("Extent Lists: block_size_srch", "[extent_list]")
{
    std::vector<WT_SIZE **> stack(WT_SKIP_MAXDEPTH, nullptr);

    SECTION("empty size list yields first elements")
    {
        std::vector<WT_SIZE *> head(WT_SKIP_MAXDEPTH, nullptr);

        __ut_block_size_srch(&head[0], 0, &stack[0]);

        for (int i = 0; i < WT_SKIP_MAXDEPTH; i++)
            REQUIRE(stack[i] == &head[i]);
    }

    SECTION("exact size match returns matching list element")
    {
        auto wrapper = SizeListWrapper();
        auto &head = wrapper._raw_list;

        create_default_test_size_list(wrapper);

        head[0]->size = 1;
        head[1]->size = 2;
        head[2]->size = 3;

        __ut_block_size_srch(&head[0], 2, &stack[0]);

        /*
         * For each level of the extent list, if the searched-for element was visible, we should
         * point to it. otherwise, we should point to the next-largest item.
         */
        REQUIRE((*stack[0])->size == 2);
        REQUIRE((*stack[1])->size == 2);
        REQUIRE((*stack[2])->size == 3);
    }

    SECTION("search for item larger than maximum in list returns end of list")
    {
        auto wrapper = SizeListWrapper();
        auto &head = wrapper._raw_list;

        create_default_test_size_list(wrapper);

        head[0]->size = 1;
        head[1]->size = 2;
        head[2]->size = 3;

        __ut_block_size_srch(&head[0], 4, &stack[0]);

        REQUIRE(stack[0] == &head[2]->next[0]);
        REQUIRE(stack[1] == &head[2]->next[1]);
        REQUIRE(stack[2] == &head[2]->next[2]);
        for (int i = 3; i < WT_SKIP_MAXDEPTH; i++)
            REQUIRE(stack[i] == &head[i]);
    }
}
