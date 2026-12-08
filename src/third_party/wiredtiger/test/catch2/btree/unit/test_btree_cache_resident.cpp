/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>

#include "wt_internal.h"
#include "../../wrappers/connection_wrapper.h"

/*
 * A newly created tree is bulk-loadable and has eviction disabled until its first insert. A
 * cache-resident tree must keep eviction disabled after that insert.
 */
TEST_CASE("Eviction stays disabled on a cache-resident tree after its first insert", "[btree]")
{
    connection_wrapper conn("WT_TEST_btree_cache_resident");
    WT_SESSION *session = reinterpret_cast<WT_SESSION *>(conn.create_session());

    auto evict_disabled_after_first_insert = [&](const char *uri, const char *config) {
        REQUIRE(session->create(session, uri, config) == 0);

        WT_CURSOR *cursor;
        REQUIRE(session->open_cursor(session, uri, nullptr, nullptr, &cursor) == 0);
        cursor->set_key(cursor, "key");
        cursor->set_value(cursor, "value");
        REQUIRE(cursor->insert(cursor) == 0);

        const int32_t disabled = __wt_atomic_load_int32_relaxed(&CUR2BT(cursor)->evict_disabled);
        REQUIRE(cursor->close(cursor) == 0);
        return disabled;
    };

    SECTION("cache-resident tree")
    {
        CHECK(evict_disabled_after_first_insert(
                "file:cache_resident", "key_format=S,value_format=S,cache_resident=true") == 1);
    }

    SECTION("ordinary tree")
    {
        CHECK(
          evict_disabled_after_first_insert("file:ordinary", "key_format=S,value_format=S") == 0);
    }
}
