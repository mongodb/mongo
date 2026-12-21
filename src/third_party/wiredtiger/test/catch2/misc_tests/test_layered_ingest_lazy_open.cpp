/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <string>

#include <catch2/catch.hpp>

#include "wiredtiger.h"
#include "wt_internal.h"
#include "utils.h"
#include "wrappers/connection_wrapper.h"
#include "layered_disagg_utils.h"
#include "test_util.h"

/*
 * test_layered_ingest_lazy_open.cpp
 *
 * Opening a layered table or picking up a checkpoint leaves its ingest table closed. The first
 * operation that needs the ingest table opens it.
 */

static const std::string LEADER_HOME = "WT_TEST.layered_ingest_lazy_open_leader";
static const std::string FOLLOWER_HOME = "WT_TEST.layered_ingest_lazy_open_follower";
static const std::string LAYERED_URI = "layered:test_layered_ingest_lazy_open";
static const std::string INGEST_URI = "file:test_layered_ingest_lazy_open.wt_ingest";
static const char *TABLE_CFG = "key_format=S,value_format=S,block_manager=disagg,type=layered";

/*
 * put --
 *     Commit one row at the given timestamp.
 */
static void
put(WT_SESSION *session, const char *key, const char *commit_cfg)
{
    WT_CURSOR *cursor;

    REQUIRE(session->begin_transaction(session, nullptr) == 0);
    REQUIRE(session->open_cursor(session, LAYERED_URI.c_str(), nullptr, nullptr, &cursor) == 0);
    cursor->set_key(cursor, key);
    cursor->set_value(cursor, "value");
    REQUIRE(cursor->insert(cursor) == 0);
    REQUIRE(cursor->close(cursor) == 0);
    REQUIRE(session->commit_transaction(session, commit_cfg) == 0);
}

/*
 * ingest_is_open --
 *     Return whether the connection has an open data handle for the ingest table.
 */
static bool
ingest_is_open(WT_SESSION *wt_session)
{
    WT_DATA_HANDLE *dhandle;
    WT_SESSION_IMPL *session = (WT_SESSION_IMPL *)wt_session;
    bool is_open = false;

    __wt_readlock(session, &S2C(session)->dhandle_lock);
    TAILQ_FOREACH (dhandle, &S2C(session)->dhqh, q)
        if (INGEST_URI == dhandle->name && F_ISSET(dhandle, WT_DHANDLE_OPEN))
            is_open = true;
    __wt_readunlock(session, &S2C(session)->dhandle_lock);
    return (is_open);
}

TEST_CASE("Layered follower: the ingest table is opened by the first operation that needs it",
  "[layered_ingest_lazy_open]")
{
    create_shared_page_log(LEADER_HOME, FOLLOWER_HOME);

    connection_wrapper conn_leader_wrap(LEADER_HOME, layered_disagg_build_cfg("leader").c_str());
    WT_CONNECTION *conn_leader = conn_leader_wrap.get_wt_connection();
    WT_SESSION *session_leader = (WT_SESSION *)conn_leader_wrap.create_session();
    REQUIRE(session_leader->create(session_leader, LAYERED_URI.c_str(), TABLE_CFG) == 0);
    REQUIRE(conn_leader->set_timestamp(conn_leader, "oldest_timestamp=1") == 0);
    put(session_leader, "key 1", "commit_timestamp=10");
    layered_disagg_leader_checkpoint(conn_leader, session_leader, 0x10);

    connection_wrapper conn_follow_wrap(
      FOLLOWER_HOME, layered_disagg_build_cfg("follower").c_str());
    WT_CONNECTION *conn_follow = conn_follow_wrap.get_wt_connection();
    WT_SESSION *session_follow = (WT_SESSION *)conn_follow_wrap.create_session();
    layered_disagg_pickup_latest_checkpoint(conn_follow, session_follow);

    /* Open the layered table, then pick up another checkpoint while it is open. */
    WT_CURSOR *cursor;
    REQUIRE(session_follow->open_cursor(
              session_follow, LAYERED_URI.c_str(), nullptr, nullptr, &cursor) == 0);
    REQUIRE(cursor->close(cursor) == 0);
    put(session_leader, "key 2", "commit_timestamp=20");
    layered_disagg_leader_checkpoint(conn_leader, session_leader, 0x20);
    layered_disagg_pickup_latest_checkpoint(conn_follow, session_follow);
    CHECK_FALSE(ingest_is_open(session_follow));

    /* The first operation on the layered table opens the ingest table. */
    REQUIRE(session_follow->open_cursor(
              session_follow, LAYERED_URI.c_str(), nullptr, nullptr, &cursor) == 0);
    cursor->set_key(cursor, "key 2");
    REQUIRE(cursor->search(cursor) == 0);
    CHECK(ingest_is_open(session_follow));
    REQUIRE(cursor->close(cursor) == 0);
}
