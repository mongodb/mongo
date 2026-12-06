/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */
#include <cstring>
#include <string>

#include <catch2/catch.hpp>

#include "wiredtiger.h"
#include "wt_internal.h"
#include "../../utils.h"
#include "../../wrappers/connection_wrapper.h"

TEST_CASE("next_raw_key_value_batch_column_store", "[cursor]")
{
    connection_wrapper conn(DB_HOME);
    WT_SESSION *session = &conn.create_session()->iface;

    for (const char *uri : {"file:column_store.wt", "table:column_store"}) {
        INFO(uri);
        REQUIRE(session->create(session, uri, "key_format=r,value_format=S") == 0);

        WT_CURSOR *cursor = nullptr;
        REQUIRE(session->open_cursor(session, uri, nullptr, nullptr, &cursor) == 0);
        cursor->set_key(cursor, static_cast<uint64_t>(1));
        cursor->set_value(cursor, "v1");
        REQUIRE(cursor->insert(cursor) == 0);
        REQUIRE(cursor->reset(cursor) == 0);

        /* The batch API only works on row-store. */
        WT_ITEM key{}, value{};
        size_t n = 0;
        REQUIRE(cursor->next_raw_key_value_batch(cursor, &key, &value, 1, &n) == ENOTSUP);

        REQUIRE(cursor->close(cursor) == 0);
    }

    REQUIRE(session->close(session, nullptr) == 0);
}

static void
insert_key_value(WT_CURSOR *cursor, const char *key, const char *value)
{
    cursor->set_key(cursor, key);
    cursor->set_value(cursor, value);
    REQUIRE(cursor->insert(cursor) == 0);
}

static void
check_batch_item(const WT_ITEM &item, const char *expected)
{
    REQUIRE(item.size == strlen(expected) + 1);
    REQUIRE(memcmp(item.data, expected, item.size) == 0);
}

/*
 * A prepared update on the third of five keys stops the batch part way through. The batch keeps
 * what it found before the conflict, reports the conflict on the next call, and then resumes on the
 * conflicting key once the prepared transaction is resolved.
 */
static void
check_prepare_conflict_mid_batch(bool commit_prepared)
{
    connection_wrapper conn(DB_HOME);
    WT_SESSION *session = &conn.create_session()->iface;
    WT_SESSION *prepare_session = &conn.create_session()->iface;
    const char *uri = "file:f.wt";
    REQUIRE(session->create(session, uri, "key_format=S,value_format=S") == 0);

    WT_CURSOR *cursor = nullptr;
    REQUIRE(session->open_cursor(session, uri, nullptr, nullptr, &cursor) == 0);
    REQUIRE(session->begin_transaction(session, nullptr) == 0);
    insert_key_value(cursor, "k1", "v1");
    insert_key_value(cursor, "k2", "v2");
    insert_key_value(cursor, "k3", "v3");
    insert_key_value(cursor, "k4", "v4");
    insert_key_value(cursor, "k5", "v5");
    REQUIRE(session->commit_transaction(session, "commit_timestamp=10") == 0);
    REQUIRE(cursor->reset(cursor) == 0);

    WT_CURSOR *prepare_cursor = nullptr;
    REQUIRE(
      prepare_session->open_cursor(prepare_session, uri, nullptr, nullptr, &prepare_cursor) == 0);
    REQUIRE(prepare_session->begin_transaction(prepare_session, nullptr) == 0);
    prepare_cursor->set_key(prepare_cursor, "k3");
    prepare_cursor->set_value(prepare_cursor, "prepared");
    REQUIRE(prepare_cursor->update(prepare_cursor) == 0);
    REQUIRE(prepare_session->prepare_transaction(prepare_session, "prepare_timestamp=20") == 0);

    /* Reading after the prepare timestamp makes the prepared update a conflict. */
    REQUIRE(session->begin_transaction(session, "read_timestamp=25") == 0);

    WT_ITEM keys[10] = {}, values[10] = {};
    size_t n = 0;
    REQUIRE(cursor->next_raw_key_value_batch(cursor, keys, values, 10, &n) == 0);
    REQUIRE(n == 2);
    check_batch_item(keys[0], "k1");
    check_batch_item(values[0], "v1");
    check_batch_item(keys[1], "k2");
    check_batch_item(values[1], "v2");

    /* The conflict is still there, so it is now reported to the caller. */
    n = 0;
    REQUIRE(cursor->next_raw_key_value_batch(cursor, keys, values, 10, &n) == WT_PREPARE_CONFLICT);

    if (commit_prepared)
        REQUIRE(prepare_session->commit_transaction(
                  prepare_session, "commit_timestamp=30,durable_timestamp=30") == 0);
    else
        REQUIRE(prepare_session->rollback_transaction(prepare_session, nullptr) == 0);

    /* Either way the reader doesn't see the prepared value, and the walk resumes at k3. */
    n = 0;
    REQUIRE(cursor->next_raw_key_value_batch(cursor, keys, values, 10, &n) == 0);
    REQUIRE(n == 3);
    check_batch_item(keys[0], "k3");
    check_batch_item(values[0], "v3");
    check_batch_item(keys[1], "k4");
    check_batch_item(values[1], "v4");
    check_batch_item(keys[2], "k5");
    check_batch_item(values[2], "v5");
    REQUIRE(cursor->next_raw_key_value_batch(cursor, keys, values, 10, &n) == WT_NOTFOUND);

    REQUIRE(session->rollback_transaction(session, nullptr) == 0);
    REQUIRE(prepare_cursor->close(prepare_cursor) == 0);
    REQUIRE(cursor->close(cursor) == 0);
    REQUIRE(prepare_session->close(prepare_session, nullptr) == 0);
    REQUIRE(session->close(session, nullptr) == 0);
}

TEST_CASE("next_raw_key_value_batch_prepare_conflict_then_rollback", "[cursor]")
{
    check_prepare_conflict_mid_batch(false);
}

TEST_CASE("next_raw_key_value_batch_prepare_conflict_then_commit", "[cursor]")
{
    check_prepare_conflict_mid_batch(true);
}
