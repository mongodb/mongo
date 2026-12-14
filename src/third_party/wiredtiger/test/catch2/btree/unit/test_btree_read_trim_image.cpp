/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>
#include <cstring>

#include "wt_internal.h"
#include "../../wrappers/connection_wrapper.h"

/*
 * A page image read into a buffer that is more than twice the page size is copied into a buffer of
 * the page size. Otherwise the buffer is left alone.
 */
namespace {
constexpr size_t page_size = 1000;

/* Build an item holding a page image of the given size in a buffer of the given size. */
void
make_image(WT_SESSION_IMPL *session, WT_ITEM *image, size_t buf_size)
{
    WT_CLEAR(*image);
    REQUIRE(__wt_buf_initsize(session, image, buf_size) == 0);
    memset(image->mem, 0xab, image->memsize);

    WT_PAGE_HEADER *dsk = static_cast<WT_PAGE_HEADER *>(image->mem);
    memset(dsk, 0, sizeof(WT_PAGE_HEADER));
    dsk->mem_size = (uint32_t)page_size;
}

int64_t
trimmed_count(WT_SESSION_IMPL *session)
{
    return (S2C(session)->stats[session->stat_conn_bucket]->cache_read_trimmed);
}
} // namespace

TEST_CASE("Page read buffer is trimmed only when mostly unused", "[btree]")
{
    connection_wrapper conn("WT_TEST_btree_read_trim_image", "create,statistics=(all)");
    WT_SESSION_IMPL *session = conn.create_session();

    SECTION("buffer much larger than the page")
    {
        WT_ITEM image;
        make_image(session, &image, 4 * page_size);
        const int64_t before = trimmed_count(session);

        REQUIRE(__wti_page_read_trim_image(session, &image) == 0);

        CHECK(image.memsize < 2 * page_size);
        CHECK(image.memsize >= page_size);
        CHECK(image.size == page_size);
        CHECK(image.data == image.mem);
        CHECK(static_cast<const WT_PAGE_HEADER *>(image.data)->mem_size == page_size);
        CHECK(static_cast<const uint8_t *>(image.data)[page_size - 1] == 0xab);
        CHECK(trimmed_count(session) == before + 1);
        __wt_buf_free(session, &image);
    }

    SECTION("buffer exactly twice the page")
    {
        WT_ITEM image;
        make_image(session, &image, 2 * page_size);
        const size_t memsize = image.memsize;
        const void *mem = image.mem;
        const int64_t before = trimmed_count(session);

        REQUIRE(__wti_page_read_trim_image(session, &image) == 0);

        CHECK(image.memsize == memsize);
        CHECK(image.mem == mem);
        CHECK(trimmed_count(session) == before);
        __wt_buf_free(session, &image);
    }

    SECTION("buffer just over twice the page")
    {
        WT_ITEM image;
        make_image(session, &image, 2 * page_size + 1);
        REQUIRE(image.memsize > 2 * page_size);
        const int64_t before = trimmed_count(session);

        REQUIRE(__wti_page_read_trim_image(session, &image) == 0);

        CHECK(image.memsize < 2 * page_size);
        CHECK(trimmed_count(session) == before + 1);
        __wt_buf_free(session, &image);
    }

    SECTION("memory mapped image with no allocated buffer")
    {
        WT_ITEM image;
        make_image(session, &image, 4 * page_size);
        WT_ITEM mapped;
        WT_CLEAR(mapped);
        mapped.data = image.mem;
        mapped.size = page_size;
        const int64_t before = trimmed_count(session);

        REQUIRE(__wti_page_read_trim_image(session, &mapped) == 0);

        CHECK(mapped.data == image.mem);
        CHECK(mapped.mem == nullptr);
        CHECK(trimmed_count(session) == before);
        __wt_buf_free(session, &image);
    }
}
