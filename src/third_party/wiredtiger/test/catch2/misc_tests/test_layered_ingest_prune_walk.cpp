/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#ifndef _WIN32

#include <string>

#include <catch2/catch.hpp>

#include "wiredtiger.h"
#include "wt_internal.h"
#include "utils.h"
#include "wrappers/connection_wrapper.h"
#include "layered_disagg_utils.h"
#include "test_util.h"

/*
 * test_layered_ingest_prune_walk.cpp
 *
 * When a disaggregated follower picks up a checkpoint, every open layered table's ingest btree gets
 * its prune timestamp advanced to the checkpoint's timestamp.
 */

static const std::string LEADER_HOME = "WT_TEST.layered_ingest_prune_walk_leader";
static const std::string FOLLOWER_HOME = "WT_TEST.layered_ingest_prune_walk_follower";
static const char *TABLE_CFG = "key_format=S,value_format=S,block_manager=disagg,type=layered";
static const int TABLE_COUNT = 4;

/*
 * table_name --
 *     Return the name of a numbered layered table.
 */
static std::string
table_name(int i)
{
    return ("test_layered_ingest_prune_walk_" + std::to_string(i));
}

/*
 * create_all --
 *     Create every layered table.
 */
static void
create_all(WT_SESSION *session)
{
    for (int i = 0; i < TABLE_COUNT; i++)
        REQUIRE(session->create(session, ("layered:" + table_name(i)).c_str(), TABLE_CFG) == 0);
}

/*
 * put_all --
 *     Commit one row into every table at the given timestamp, from a session that is closed
 *     afterwards so no cursor stays open.
 */
static void
put_all(connection_wrapper &conn_wrap, const char *value, uint32_t commit_ts)
{
    WT_CURSOR *cursor;
    WT_SESSION *session;
    char cfg[64];

    session = (WT_SESSION *)conn_wrap.create_session();
    REQUIRE(session->begin_transaction(session, nullptr) == 0);
    for (int i = 0; i < TABLE_COUNT; i++) {
        REQUIRE(session->open_cursor(
                  session, ("layered:" + table_name(i)).c_str(), nullptr, nullptr, &cursor) == 0);
        cursor->set_key(cursor, "key");
        cursor->set_value(cursor, value);
        REQUIRE(cursor->insert(cursor) == 0);
        REQUIRE(cursor->close(cursor) == 0);
    }
    testutil_snprintf(cfg, sizeof(cfg), "commit_timestamp=%x", commit_ts);
    REQUIRE(session->commit_transaction(session, cfg) == 0);
    REQUIRE(session->close(session, nullptr) == 0);
}

/*
 * check_prune_timestamps --
 *     Check that every table's ingest btree has the expected prune timestamp.
 */
static void
check_prune_timestamps(connection_wrapper &conn_wrap, wt_timestamp_t expected)
{
    WT_BTREE *btree;
    WT_CURSOR *cursor;
    WT_SESSION *session;

    session = (WT_SESSION *)conn_wrap.create_session("debug=(allow_internal_access=true)");
    for (int i = 0; i < TABLE_COUNT; i++) {
        INFO("table " << table_name(i));
        REQUIRE(session->open_cursor(session, ("file:" + table_name(i) + ".wt_ingest").c_str(),
                  nullptr, nullptr, &cursor) == 0);
        btree = (WT_BTREE *)((WT_CURSOR_BTREE *)cursor)->dhandle->handle;
        CHECK(__wt_atomic_load_uint64_relaxed(&btree->prune_timestamp) == expected);
        REQUIRE(cursor->close(cursor) == 0);
    }
    REQUIRE(session->close(session, nullptr) == 0);
}

TEST_CASE("Layered follower: checkpoint pickup advances the prune timestamp of every ingest table",
  "[layered_ingest_prune_walk]")
{
    testutil_system("rm -rf %s %s && mkdir -p %s/kv_home %s && ln -s ../%s/kv_home %s/kv_home",
      LEADER_HOME.c_str(), FOLLOWER_HOME.c_str(), LEADER_HOME.c_str(), FOLLOWER_HOME.c_str(),
      LEADER_HOME.c_str(), FOLLOWER_HOME.c_str());

    connection_wrapper conn_leader_wrap(LEADER_HOME, layered_disagg_build_cfg("leader").c_str());
    WT_CONNECTION *conn_leader = conn_leader_wrap.get_wt_connection();
    WT_SESSION *session_leader = (WT_SESSION *)conn_leader_wrap.create_session();
    create_all(session_leader);
    REQUIRE(conn_leader->set_timestamp(conn_leader, "oldest_timestamp=1") == 0);

    put_all(conn_leader_wrap, "value 1", 0x10);
    layered_disagg_leader_checkpoint(conn_leader, session_leader, 0x10);

    connection_wrapper conn_follow_wrap(
      FOLLOWER_HOME, layered_disagg_build_cfg("follower").c_str());
    WT_CONNECTION *conn_follow = conn_follow_wrap.get_wt_connection();
    WT_SESSION *session_follow = (WT_SESSION *)conn_follow_wrap.create_session();
    create_all(session_follow);

    /* Replicate each write into the follower's ingest tables, then pick up the checkpoint. */
    put_all(conn_follow_wrap, "value 1", 0x10);
    /* Before picking up the checkpoint, the prune timestamp should be 0. */
    check_prune_timestamps(conn_follow_wrap, 0);
    layered_disagg_pickup_latest_checkpoint(conn_follow, session_follow);
    check_prune_timestamps(conn_follow_wrap, 0x10);

    put_all(conn_leader_wrap, "value 2", 0x20);
    put_all(conn_follow_wrap, "value 2", 0x20);
    layered_disagg_leader_checkpoint(conn_leader, session_leader, 0x20);
    layered_disagg_pickup_latest_checkpoint(conn_follow, session_follow);
    check_prune_timestamps(conn_follow_wrap, 0x20);
}

#endif /* !_WIN32 */
