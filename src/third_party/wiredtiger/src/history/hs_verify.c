/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

typedef struct {
    WT_ITEM *key;             /* The key, copied out of the cursor's memory. */
    WT_TIME_WINDOW newest_tw; /* Time window of the newest record seen for the key. */
    WT_TIME_WINDOW live_tw;   /* Time window of the data store's value for the key. */
    bool open;                /* Records for this key are being tracked. */
    bool searched;            /* The data store has been searched for this key. */
    bool exists;              /* That search found the key. */
    bool live_valid;          /* That search resolved a visible value into live_tw. */
} WT_HS_VERIFY_CHAIN;

/*
 * __hs_verify_checkpoint_oldest --
 *     Return the oldest timestamp of the checkpoint the data store was read at, if it was read at a
 *     shared checkpoint. WT_TS_NONE otherwise.
 */
static WT_INLINE wt_timestamp_t
__hs_verify_checkpoint_oldest(WT_SESSION_IMPL *session, WT_DATA_HANDLE *dhandle)
{
    if (__wt_dhandle_shared_btree_kind(dhandle) != WT_SHARED_BTREE_CHECKPOINT)
        return (WT_TS_NONE);

    /* The value is only stable, and only describes the data store being walked, under the lock. */
    WT_ASSERT_SPINLOCK_OWNED(session, &S2C(session)->checkpoint_lock);

    return (__wt_atomic_load_uint64_acquire(
      &S2C(session)->disaggregated_storage.last_checkpoint_oldest_timestamp));
}

/*
 * __hs_verify_ts_stable_cmp --
 *     Verify that a history store record's start and stop timestamps are valid against the global
 *     stable timestamp.
 */
static int
__hs_verify_ts_stable_cmp(WT_SESSION_IMPL *session, WT_ITEM *key, const char *key_format,
  wt_timestamp_t start_ts, wt_timestamp_t stop_ts, wt_timestamp_t stable_timestamp, WT_ITEM *tmp)
{
    wt_timestamp_t failed_ts;
    char tp_string[2][WT_TS_INT_STRING_SIZE];
    bool start;

    if (!__wt_ts_stable_violation(start_ts, stop_ts, stable_timestamp, &start, &failed_ts))
        return (0);

    WT_RET_MSG(session, WT_ERROR,
      "Value in history store for key {%s} has failed verification with a %s timestamp of %s "
      "greater than the stable_timestamp of %s",
      __wt_key_string(session, key->data, key->size, key_format, tmp), start ? "start" : "stop",
      __wt_timestamp_to_string(failed_ts, tp_string[0]),
      __wt_timestamp_to_string(stable_timestamp, tp_string[1]));
}

/*
 * __hs_verify_ds_search --
 *     Check the data store for a history store key. If data store entry is found and its timestamp
 *     window is needed to check for overlaps with the history store entry, read it back.
 */
static int
__hs_verify_ds_search(WT_SESSION_IMPL *session, WT_CURSOR_BTREE *ds_cbt, WT_ITEM *key,
  bool read_time_window, WT_HS_VERIFY_CHAIN *chain)
{
    WT_DECL_RET;
    uint64_t recno;
    const uint8_t *up;

    if (CUR2BT(ds_cbt)->type == BTREE_ROW) {
        WT_WITH_PAGE_INDEX(session, ret = __wt_row_search(ds_cbt, key, false, NULL, false, NULL));
    } else {
        up = (const uint8_t *)key->data;
        WT_RET(__wt_vunpack_uint(&up, key->size, &recno));
        WT_WITH_PAGE_INDEX(session, ret = __wt_col_search(ds_cbt, recno, NULL, false, NULL));
    }
    WT_RET(ret);

    chain->exists = ds_cbt->compare == 0;
    if (chain->exists && read_time_window)
        chain->live_valid = __wt_read_cell_time_window(ds_cbt, &chain->live_tw);

    return (__cursor_reset(ds_cbt));
}

/*
 * __hs_verify_chain_close --
 *     Verify a key's latest history store entry time window against the corresponding data store
 *     entry's current time window, if a corresponding data store entry exists. This check doesn't
 *     verify whether a data store entry should exist, so a missing entry is not an error.
 */
static int
__hs_verify_chain_close(
  WT_SESSION_IMPL *session, WT_CURSOR_BTREE *ds_cbt, WT_HS_VERIFY_CHAIN *chain, WT_ITEM *tmp)
{
    WT_TIME_WINDOW *live_tw, *newest_tw;
    char ts_string[2][WT_TS_INT_STRING_SIZE];

    /*
     * A non-precise checkpoint can write a page before a later eviction moves that page's older
     * versions into the history store, and then capture those history store records in the same
     * checkpoint. The two files are not a snapshot of a single point in time, so only the ordering
     * among the history store records themselves can be trusted; comparing them against the data
     * store's page image reports overlaps that never coexisted.
     *
     * FIXME-WT-18319: This is the connection's current setting, not the one in effect when the
     * checkpoint was written. A checkpoint written without precise checkpoints and then verified by
     * a connection that enables them is still exposed to the skew, until the pages involved are
     * reconciled again or the stale history store records become obsolete.
     */
    if (!F_ISSET(S2C(session), WT_CONN_PRECISE_CHECKPOINT))
        return (0);

    if (!chain->searched)
        WT_RET(__hs_verify_ds_search(session, ds_cbt, chain->key, true, chain));

    if (!chain->live_valid)
        return (0);

    live_tw = &chain->live_tw;
    newest_tw = &chain->newest_tw;

    if (live_tw->start_ts != WT_TS_NONE && newest_tw->start_ts < live_tw->start_ts &&
      live_tw->start_ts < newest_tw->stop_ts &&
      !(newest_tw->start_ts == WT_TS_NONE && newest_tw->stop_ts == live_tw->stop_ts))
        WT_RET_MSG(session, WT_ERROR,
          "key %s has an overlap of timestamp ranges between history store stop timestamp %s being "
          "newer than the data store's timestamp range having start timestamp %s",
          __wt_buf_set_printable_format(
            session, chain->key->data, chain->key->size, CUR2BT(ds_cbt)->key_format, false, tmp),
          __wt_timestamp_to_string(newest_tw->stop_ts, ts_string[0]),
          __wt_timestamp_to_string(live_tw->start_ts, ts_string[1]));

    return (0);
}

/*
 * __hs_verify_id --
 *     Verify the history store for a single btree. Given a cursor to the tree, walk all history
 *     store keys. History store records for a key are grouped as they are walked. For each group,
 *     compare the timestamp ranges of adjacent history store records to check for overlaps, and
 *     verify consistency with the data store. This function assumes any caller has already opened a
 *     cursor to the history store.
 */
static int
__hs_verify_id(WT_SESSION_IMPL *session, WT_CURSOR *hs_cursor, WT_CURSOR_BTREE *ds_cbt,
  uint32_t this_btree_id, wt_timestamp_t checkpoint_oldest_ts, wt_timestamp_t stable_timestamp,
  bool per_key_checks)
{
    WT_DECL_ITEM(tmp);
    WT_DECL_RET;
    WT_HS_VERIFY_CHAIN chain;
    WT_ITEM key;
    WT_TIME_WINDOW *hs_tw;
    wt_timestamp_t hs_start_ts;
    uint64_t hs_counter;
    uint32_t btree_id;
    int cmp;
    char ts_string[2][WT_TS_INT_STRING_SIZE];
    bool check_data_store;
    uint64_t vrfy_keys_checked = 0;

    WT_CLEAR(key);
    WT_CLEAR(chain);
    WT_TIME_WINDOW_INIT(&chain.newest_tw);
    WT_TIME_WINDOW_INIT(&chain.live_tw);
    check_data_store = per_key_checks && F_ISSET(S2C(session), WT_CONN_PRECISE_CHECKPOINT);

    WT_ERR(__wt_scr_alloc(session, 0, &tmp));
    WT_ERR(__wt_scr_alloc(session, 0, &chain.key));

    /*
     * If using standard cursors, we need to skip the non-globally visible tombstones in the data
     * table to verify the corresponding entries in the history store are too present in the data
     * store. Though this is not required currently as we are directly searching btree cursors,
     * leave it here in case we switch to standard cursors.
     */
    F_SET(&ds_cbt->iface, WT_CURSTD_IGNORE_TOMBSTONE);

    /*
     * The caller is responsible for positioning the history store cursor at the first record to
     * verify. When we return after moving to a new key the caller is responsible for keeping the
     * cursor there or deciding they're done.
     */
    for (; ret == 0; ret = hs_cursor->next(hs_cursor)) {
        /*
         * If the btree id does not match the previous one, we're done. It is up to the caller to
         * set up for the next tree and call us, if they choose.
         */
        WT_ERR(hs_cursor->get_key(hs_cursor, &btree_id, &key, &hs_start_ts, &hs_counter));
        if (btree_id != this_btree_id)
            break;

        __wt_hs_upd_time_window(hs_cursor, &hs_tw);

        /* Nothing prepared is ever written to the history store. */
        if (WT_TIME_WINDOW_HAS_PREPARE(hs_tw)) {
            F_SET_ATOMIC_32(S2C(session), WT_CONN_DATA_CORRUPTION);
            WT_ERR_PANIC(session, WT_PANIC,
              "the history store holds a prepared time window for key %s in the data store %s",
              __wt_key_string(session, key.data, key.size, CUR2BT(ds_cbt)->key_format, &key),
              session->dhandle->name);
        }

        /*
         * The records for a key are contiguous and ordered oldest to newest, so a change of key
         * closes out the records before it and starts a new group.
         */
        cmp = 1;
        if (chain.open)
            WT_ERR(__wt_compare(session, NULL, &key, chain.key, &cmp));

        if (cmp != 0) {
            if (chain.open && per_key_checks) {
                WT_ERR(__hs_verify_chain_close(session, ds_cbt, &chain, tmp));
                vrfy_keys_checked++;
            }

            /*
             * Copy the key memory into our scratch buffer. The key will get invalidated on our next
             * cursor iteration.
             */
            WT_ERR(__wt_buf_set(session, chain.key, key.data, key.size));
            chain.open = true;
            chain.searched = chain.exists = chain.live_valid = false;
            WT_TIME_WINDOW_INIT(&chain.live_tw);

            if (per_key_checks)
                WT_STAT_CONN_INCR(session, session_table_verify_hs_keys_checked);
        } else if (per_key_checks) {
            /*
             * Verify the newer record's start is later than the older record's stop. Skip cases
             * where we don't have a start timestamp or if we have multiple entries at the same
             * start timestamp. In the latter case, it's because we don't want to compare the
             * "first" entry's start timestamp to the stop timestamp of the "later" entry (or
             * entries), because we expect those to overlap.
             */
            if (hs_start_ts != WT_TS_NONE && chain.newest_tw.start_ts < hs_start_ts &&
              hs_start_ts < chain.newest_tw.stop_ts &&
              !(chain.newest_tw.start_ts == WT_TS_NONE &&
                chain.newest_tw.stop_ts == hs_tw->stop_ts)) {
                WT_ERR_MSG(session, WT_ERROR,
                  "key %s has an overlap of timestamp ranges between history store stop timestamp "
                  "%s being newer than a more recent timestamp range having start timestamp %s",
                  __wt_buf_set_printable_format(session, chain.key->data, chain.key->size,
                    CUR2BT(ds_cbt)->key_format, false, tmp),
                  __wt_timestamp_to_string(chain.newest_tw.stop_ts, ts_string[0]),
                  __wt_timestamp_to_string(hs_start_ts, ts_string[1]));
            }
        }

        if (per_key_checks && stable_timestamp != WT_TS_NONE)
            WT_ERR(__hs_verify_ts_stable_cmp(session, &key, CUR2BT(ds_cbt)->key_format, hs_start_ts,
              hs_tw->stop_ts, stable_timestamp, tmp));

        /*
         * A follower's own oldest timestamp trails the one that wrote the checkpoint, so its cursor
         * still hands back records that reconciliation had already written off when it dropped
         * their keys from the page image. Skip those, as the writer's own cursor did. The last
         * checked key is left alone so that any remaining record for this key is judged on its own
         * window rather than excused by this one.
         */
        if (!chain.exists && !__wt_time_window_stop_obsolete_at(hs_tw, checkpoint_oldest_ts)) {
            WT_ERR(__hs_verify_ds_search(session, ds_cbt, &key, check_data_store, &chain));
            chain.searched = true;

            /*
             * The history store cursor judged this record live before we searched the data store,
             * but global visibility only ever advances: a record that has since become obsolete was
             * never an orphan, the two checks simply straddled the change. Recheck it, and leave
             * the last checked key alone so that any remaining record for this key is judged on its
             * own window rather than excused by this one.
             */
            if (!chain.exists && !__wt_txn_tw_stop_visible_all(session, hs_tw)) {
                F_SET_ATOMIC_32(S2C(session), WT_CONN_DATA_CORRUPTION);
                /* Note that we are reformatting the HS key here. */
                WT_ERR_PANIC(session, WT_PANIC,
                  "the associated history store key %s was not found in the data store %s",
                  __wt_key_string(session, key.data, key.size, CUR2BT(ds_cbt)->key_format, &key),
                  session->dhandle->name);
            }
        }

        WT_TIME_WINDOW_COPY(&chain.newest_tw, hs_tw);
    }
    WT_ERR_NOTFOUND_OK(ret, true);

    if (chain.open && per_key_checks) {
        WT_TRET(__hs_verify_chain_close(session, ds_cbt, &chain, tmp));
        vrfy_keys_checked++;
    }
    WT_STAT_CONN_INCRV(session, verify_hs_keys, vrfy_keys_checked);

err:
    F_CLR(&ds_cbt->iface, WT_CURSTD_IGNORE_TOMBSTONE);
    WT_ASSERT(session, key.mem == NULL && key.memsize == 0);
    __wt_scr_free(session, &chain.key);
    __wt_scr_free(session, &tmp);
    return (ret);
}

/*
 * __hs_verify_cursor_open --
 *     Open a history store cursor for verify. A stable btree opened from a checkpoint pins the
 *     shared history store checkpoint that goes with it, so read there rather than through a live
 *     handle: both sides of the comparison then come from the same checkpoint, and a follower does
 *     not get a live handle on a shared table. Returns a NULL cursor when the shared history store
 *     has never been checkpointed and there is nothing to verify against.
 */
static int
__hs_verify_cursor_open(WT_SESSION_IMPL *session, uint32_t btree_id, WT_CURSOR **hs_cursorp)
{
    WT_BTREE *btree;

    btree = S2BT(session);
    *hs_cursorp = NULL;

    if (__wt_dhandle_shared_btree_kind(session->dhandle) == WT_SHARED_BTREE_CHECKPOINT &&
      btree->hs_checkpoint_name == NULL)
        return (0);

    WT_RET(__wt_curhs_open(session, btree_id, btree->hs_checkpoint_name, NULL, hs_cursorp));
    F_SET(*hs_cursorp, WT_CURSTD_HS_READ_COMMITTED);

    return (0);
}

/*
 * __wt_hs_verify_one --
 *     Verify the history store for a given btree. This must be called when we are known to have
 *     exclusive access to the btree.
 */
int
__wt_hs_verify_one(
  WT_SESSION_IMPL *session, uint32_t btree_id, wt_timestamp_t stable_timestamp, bool per_key_checks)
{
    WT_CURSOR *hs_cursor;
    WT_CURSOR_BTREE ds_cbt;
    WT_DECL_RET;
    wt_timestamp_t checkpoint_oldest_ts;

    WT_STAT_CONN_SET(session, verify_state, WT_VERIFY_STATE_HS_VRFY);

    WT_RET(__hs_verify_cursor_open(session, btree_id, &hs_cursor));
    if (hs_cursor == NULL) {
        /* Report the skip once per tree. */
        __wt_verbose(session, WT_VERB_VERIFY,
          "%s: no shared history store checkpoint is pinned, skipping history store verification",
          session->dhandle->name);
        return (0);
    }

    checkpoint_oldest_ts = __hs_verify_checkpoint_oldest(session, session->dhandle);

    /* Position the hs cursor on the requested btree id, there could be nothing in the HS yet. */
    hs_cursor->set_key(hs_cursor, 1, btree_id);
    WT_ERR_NOTFOUND_OK(__wt_curhs_search_near_after(session, hs_cursor), true);
    if (ret == WT_NOTFOUND) {
        ret = 0;
        goto err;
    }

    /*
     * We are in verify and we are not able to open a standard cursor because the btree is flagged
     * as WT_BTREE_VERIFY. However, we have exclusive access to the btree so we can directly open
     * the btree cursor to work around it.
     */
    __wt_btcur_init(session, &ds_cbt);
    __wt_btcur_open(&ds_cbt);

    /* Note that the following call moves the hs cursor internally. */
    WT_ERR_NOTFOUND_OK(__hs_verify_id(session, hs_cursor, &ds_cbt, btree_id, checkpoint_oldest_ts,
                         stable_timestamp, per_key_checks),
      false);

    WT_ERR(__wt_btcur_close(&ds_cbt, false));

err:
    WT_TRET(hs_cursor->close(hs_cursor));
    return (ret);
}

/*
 * __hs_verify --
 *     Verify the history store. There can't be an entry in the history store without having the
 *     latest value for the respective key in the data store.
 */
static int
__hs_verify(WT_SESSION_IMPL *session, uint32_t hs_id)
{
    WT_CONNECTION_IMPL *conn;
    WT_CURSOR *ds_cursor, *hs_cursor;
    WT_DECL_ITEM(buf);
    WT_DECL_ITEM(ds_uri_buf);
    WT_DECL_RET;
    WT_ITEM key;
    wt_timestamp_t checkpoint_oldest_ts, hs_start_ts;
    uint64_t hs_counter;
    uint32_t btree_id;
    char *uri_data;
    const char *ds_checkpoint_name, *hs_checkpoint_name, *hs_uri;
    bool is_follower;

    WT_CLEAR(key);
    conn = S2C(session);
    ds_cursor = hs_cursor = NULL;
    hs_start_ts = WT_TS_NONE;
    hs_counter = 0;
    btree_id = WT_BTREE_ID_INVALID;
    uri_data = NULL;
    ds_checkpoint_name = hs_checkpoint_name = hs_uri = NULL;
    is_follower = __wt_conn_is_disagg(session) &&
      !__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader);

    WT_ERR(__wt_scr_alloc(session, 0, &buf));

    /*
     * On a disaggregated follower, open both the history store and data store from their latest
     * stable checkpoints. A follower cannot dirty pages, so opening live disaggregated handles
     * would trigger the leader-only assertion when page-read re-instantiates stop-timestamp
     * records.
     */
    if (is_follower) {
        WT_HS_ID_TO_URI(session, hs_id, hs_uri);
        /* The local history store does not require checkpoint-based access on follower. */
        if (hs_id == WT_HS_ID_SHARED) {
            WT_ERR_NOTFOUND_OK(
              __wt_meta_checkpoint_last_name(session, hs_uri, &hs_checkpoint_name, NULL, NULL),
              true);
            /* No checkpoint yet means the history store is empty; nothing to verify. */
            if (ret == WT_NOTFOUND) {
                ret = 0;
                goto err;
            }
            /* Only needed when verifying the shared history store on the follower. */
            WT_ERR(__wt_scr_alloc(session, 0, &ds_uri_buf));
        }
    }

    WT_ERR(__wt_curhs_open_ext(session, hs_id, 0, hs_checkpoint_name, NULL, &hs_cursor));
    F_SET(hs_cursor, WT_CURSTD_HS_READ_COMMITTED);

    /* Position the hs cursor on the first record. */
    WT_ERR_NOTFOUND_OK(hs_cursor->next(hs_cursor), true);
    if (ret == WT_NOTFOUND) {
        ret = 0;
        goto err;
    }

    /* Go through the history store and validate each btree. */
    while (ret == 0) {
        __wt_free(session, uri_data);
        __wt_free(session, ds_checkpoint_name);
        /*
         * The cursor is positioned either from above or left over from the internal call on the
         * first key of a new btree id.
         */
        WT_ERR(hs_cursor->get_key(hs_cursor, &btree_id, &key, &hs_start_ts, &hs_counter));
        if ((ret = __wt_metadata_btree_id_to_uri(session, btree_id, &uri_data)) != 0) {
            F_SET_ATOMIC_32(conn, WT_CONN_DATA_CORRUPTION);
            WT_ERR_PANIC(session, ret,
              "Unable to find btree id %" PRIu32
              " in the metadata file for the associated key '%s'.",
              btree_id, __wt_buf_set_printable(session, key.data, key.size, false, buf));
        }

        /* The shared history store holds only shared trees: read them at a checkpoint. */
        if (ds_uri_buf != NULL) {
            WT_ERR(
              __wt_meta_checkpoint_last_name(session, uri_data, &ds_checkpoint_name, NULL, NULL));
            WT_ERR(__wt_buf_fmt(session, ds_uri_buf, "%s/%s", uri_data, ds_checkpoint_name));
            WT_ERR(__wt_open_cursor(session, ds_uri_buf->data, NULL, NULL, &ds_cursor));
        } else
            WT_ERR(__wt_open_cursor(session, uri_data, NULL, NULL, &ds_cursor));
        F_SET(ds_cursor, WT_CURSOR_RAW_OK);
        checkpoint_oldest_ts =
          __hs_verify_checkpoint_oldest(session, ((WT_CURSOR_BTREE *)ds_cursor)->dhandle);
        WT_STAT_CONN_INCR(session, session_hs_verify_btrees_checked);
        WT_STAT_CONN_INCR(session, verify_btrees);

        /* Note that the following call moves the hs cursor internally. */
        WT_ERR_NOTFOUND_OK(__hs_verify_id(session, hs_cursor, (WT_CURSOR_BTREE *)ds_cursor,
                             btree_id, checkpoint_oldest_ts, WT_TS_NONE, false),
          true);

        /* We are either positioned on a different btree id or the entire HS has been parsed. */
        if (ret == WT_NOTFOUND) {
            ret = 0;
            goto err;
        }

        WT_ERR(ds_cursor->close(ds_cursor));
    }
err:
    __wt_scr_free(session, &buf);
    __wt_scr_free(session, &ds_uri_buf);
    __wt_free(session, ds_checkpoint_name);
    __wt_free(session, hs_checkpoint_name);
    __wt_free(session, uri_data);
    if (ds_cursor != NULL)
        WT_TRET(ds_cursor->close(ds_cursor));
    if (hs_cursor != NULL)
        WT_TRET(hs_cursor->close(hs_cursor));
    return (ret);
}

/*
 * __wt_hs_verify --
 *     Verify the history store. There can't be an entry in the history store without having the
 *     latest value for the respective key in the data store.
 */
int
__wt_hs_verify(WT_SESSION_IMPL *session)
{
    WT_DECL_RET;
    uint32_t hs_id;

    /* On a disaggregated follower with no checkpoint, there is nothing to verify. */
    if (__wt_conn_is_disagg(session) && !__wt_disagg_has_picked_up_checkpoint(session))
        return (0);

    uint64_t time_start = __wt_clock(session);
    hs_id = 0;
    for (;;) {
        ret = __wt_curhs_next_hs_id(session, hs_id, &hs_id);
        WT_RET_NOTFOUND_OK(ret);
        if (ret == WT_NOTFOUND) {
            uint64_t time_stop = __wt_clock(session);
            WT_STAT_CONN_INCRV(session, verify_hs_time, WT_CLOCKDIFF_US(time_stop, time_start));
            return (0);
        }
        WT_RET(__hs_verify(session, hs_id));
    }
}
