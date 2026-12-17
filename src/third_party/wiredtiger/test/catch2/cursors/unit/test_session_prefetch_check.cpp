/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>

#include "wt_internal.h"
#include "utils.h"
#include "wrappers/connection_wrapper.h"

/*
 * [test_session_prefetch_check]: session_prefetch.c
 * Set the pre-fetch counters and scan hint directly, which the Python suite cannot, to test which
 * checks a cursor's setting bypasses, and that the check reads the calling cursor's counters, or
 * the session's when there is no cursor.
 */

TEST_CASE("Session check: __wt_session_prefetch_check", "[prefetch]")
{
    connection_wrapper conn(DB_HOME, "create,prefetch=(available=true,default=false)");
    WT_SESSION_IMPL *session = conn.create_session();
    WT_SESSION *wt_session = &session->iface;
    WT_PREFETCH pf;

    REQUIRE(
      wt_session->create(wt_session, "file:prefetch_check", "key_format=S,value_format=S") == 0);
    WT_CURSOR *cursor = nullptr;
    REQUIRE(
      wt_session->open_cursor(wt_session, "file:prefetch_check", nullptr, nullptr, &cursor) == 0);
    cursor->set_key(cursor, "k1");
    cursor->set_value(cursor, "v1");
    REQUIRE(cursor->insert(cursor) == 0);
    REQUIRE(cursor->reset(cursor) == 0);
    REQUIRE(cursor->next(cursor) == 0);

    /*
     * Use the positioned cursor's leaf page. The API resets the session's data handle when next
     * returns, so set and later restore it by hand.
     */
    WT_CURSOR_BTREE *cbt = (WT_CURSOR_BTREE *)cursor;
    WT_REF *ref = cbt->ref;
    WT_DATA_HANDLE *saved_dhandle = session->dhandle;
    session->dhandle = cbt->dhandle;
    WT_CLEAR(pf);

    /*
     * A cursor with pre-fetching enabled still needs two disk reads in a row of its own; disk reads
     * through other cursors on the session do not count.
     */
    F_CLR(session, WT_SESSION_PREFETCH_ENABLED);
    session->pf.prefetch_disk_read_count = 2;
    REQUIRE(__wt_session_prefetch_check(session, &pf, ref, WT_READ_PREFETCH_ENABLED) == false);

    /* Cache hits through other cursors on the session do not reset the cursor's count either. */
    session->pf.prefetch_disk_read_count = 0;
    pf.prefetch_disk_read_count = 2;
    REQUIRE(__wt_session_prefetch_check(session, &pf, ref, WT_READ_PREFETCH_ENABLED) == true);

    /* With no cursor (e.g., verify), the session's disk reads decide. */
    REQUIRE(
      __wt_session_prefetch_check(session, &session->pf, ref, WT_READ_PREFETCH_ENABLED) == false);
    session->pf.prefetch_disk_read_count = 2;
    REQUIRE(
      __wt_session_prefetch_check(session, &session->pf, ref, WT_READ_PREFETCH_ENABLED) == true);

    /*
     * A declared scan pre-fetches without waiting for two disk reads in a row, but not on a cursor
     * that has pre-fetching disabled.
     */
    pf.prefetch_disk_read_count = 0;
    session->prefetch_scan_hint = true;
    F_SET(session, WT_SESSION_PREFETCH_ENABLED);
    REQUIRE(__wt_session_prefetch_check(session, &pf, ref, 0) == true);
    REQUIRE(__wt_session_prefetch_check(session, &pf, ref, WT_READ_PREFETCH_DISABLED) == false);
    session->prefetch_scan_hint = false;

    session->dhandle = saved_dhandle;

    REQUIRE(cursor->close(cursor) == 0);
    REQUIRE(wt_session->close(wt_session, nullptr) == 0);
}
