/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

#define WT_CONFLICT_BACKUP_MSG "the table is currently performing backup and cannot be dropped"
#define WT_CONFLICT_DHANDLE_MSG "another thread is currently holding the data handle of the table"

/*
 * __drop_file --
 *     Drop a file.
 */
static int
__drop_file(
  WT_SESSION_IMPL *session, const char *uri, bool force, const char *cfg[], bool check_visibility)
{
    WT_CONFIG_ITEM cval;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    const char *filename;
    char *metadata_cfg = NULL;
    bool id_found, remove_files;
    uint32_t id = 0;

    conn = S2C(session);

    WT_RET(__wt_config_gets(session, cfg, "remove_files", &cval));
    remove_files = cval.val != 0;

    filename = uri;
    WT_PREFIX_SKIP_REQUIRED(session, filename, "file:");

    if ((ret = __wti_schema_backup_check(session, filename)) == EBUSY)
        WT_RET_SUB(session, ret, WT_CONFLICT_BACKUP, WT_CONFLICT_BACKUP_MSG);
    WT_RET(ret);

    /* Close all btree handles associated with this file. */
    WT_WITH_HANDLE_LIST_WRITE_LOCK(
      session, ret = __wt_conn_dhandle_close_all(session, uri, true, force, check_visibility));
    if (ret == EBUSY)
        WT_RET_SUB(session, ret, WT_CONFLICT_DHANDLE, WT_CONFLICT_DHANDLE_MSG);
    WT_RET(ret);

    /* Get file id that will be used to truncate history store for the file. */
    id_found = __wt_metadata_search(session, uri, &metadata_cfg) == 0 &&
      __wt_config_getones(session, metadata_cfg, "id", &cval) == 0;
    if (id_found)
        id = (uint32_t)cval.val;

    /* Remove the metadata entry (ignore missing items). */
    WT_TRET(__wt_metadata_remove(session, uri));
    if (remove_files) {
        /*
         * Schedule the remove of the underlying physical file when the drop completes.
         */
        WT_TRET(__wt_meta_track_drop(session, filename));
        if (ret == 0 && id_found)
            __wt_meta_track_drop_defer(session, id);
    }

    __wti_debug_crash_if_flag_set(
      session, WT_CONN_DEBUG_CRASH_POINT_AFTER_DROP_FILE, "after dropping file entry", uri);

    /*
     * Schedule the truncate of the dropped file's history store content, if we can find its id from
     * the metadata. The truncate cannot be undone, so it must not run until the drop can no longer
     * fail. There is no history store to truncate for in-memory database, and we should not
     * truncate if the connection is not ready for history store operations, or if we're truncating
     * a disaggregated btree on a follower.
     */
    WT_ERR(ret);
    if (id_found && !F_ISSET(conn, WT_CONN_IN_MEMORY) && F_ISSET_ATOMIC_32(conn, WT_CONN_READY) &&
      (!__wt_conn_is_disagg(session) ||
        __wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader) ||
        !WT_BTREE_ID_SHARED(id)))
        WT_ERR(__wt_meta_track_hs_truncate(session, uri, id));
err:
    __wt_free(session, metadata_cfg);
    return (ret);
}

/*
 * __drop_colgroup --
 *     WT_SESSION::drop for a colgroup.
 */
static int
__drop_colgroup(
  WT_SESSION_IMPL *session, const char *uri, bool force, const char *cfg[], bool check_visibility)
{
    WT_COLGROUP *colgroup;
    WT_DECL_RET;
    WT_TABLE *table;

    WT_ASSERT(session, FLD_ISSET(session->lock_flags, WT_SESSION_LOCKED_TABLE_WRITE));

    /* If we can get the colgroup, detach it from the table. */
    if ((ret = __wt_schema_get_colgroup(session, uri, force, &table, &colgroup)) == 0) {
        WT_TRET(__wt_schema_drop(session, colgroup->source, cfg, check_visibility));
        if (ret == 0)
            table->cg_complete = false;
        WT_TRET(__wt_schema_release_table(session, &table));
    }

    WT_TRET(__wt_metadata_remove(session, uri));
    return (ret);
}

/*
 * __drop_index --
 *     WT_SESSION::drop for an index.
 */
static int
__drop_index(
  WT_SESSION_IMPL *session, const char *uri, bool force, const char *cfg[], bool check_visibility)
{
    WT_DECL_RET;
    WT_INDEX *idx;

    /* If we can get the index, detach it from the table. */
    if ((ret = __wti_schema_get_index(session, uri, true, force, &idx)) == 0)
        WT_TRET(__wt_schema_drop(session, idx->source, cfg, check_visibility));

    WT_TRET(__wt_metadata_remove(session, uri));
    return (ret);
}

/*
 * __drop_issue_trim --
 *     WT_SESSION::drop for a layered table.
 */
static int
__drop_issue_trim(WT_SESSION_IMPL *session, const char *uri)
{
    WT_BTREE *btree;
    WT_CONFIG_ITEM cval;
    WT_DECL_RET;
    WT_PAGE_LOG *page_log;
    uint32_t btree_id;
    char *config;
    const char *cfg[2];

    config = NULL;

    /* Lock the handle without opening it to avoid any storage accesses. */
    ret = __wt_session_get_dhandle(
      session, uri, NULL, NULL, WT_DHANDLE_EXCLUSIVE | WT_DHANDLE_LOCK_ONLY);
    if (ret == EBUSY)
        WT_RET_SUB(session, ret, WT_CONFLICT_DHANDLE, WT_CONFLICT_DHANDLE_MSG);
    WT_RET(ret);

    /*
     * A handle that was never opened carries no configuration, so read the metadata directly. The
     * caller expects ENOENT for an unknown table.
     */
    if ((ret = __wt_metadata_search(session, uri, &config)) != 0) {
        if (ret == WT_NOTFOUND)
            ret = __wt_set_return(session, ENOENT);
        WT_ERR(ret);
    }

    cfg[0] = config;
    cfg[1] = NULL;

    WT_ERR(__wt_config_getones(session, config, "id", &cval));
    btree_id = (uint32_t)cval.val;
    WT_ERR(__wt_schema_page_log_from_config(session, cfg, &page_log));

    /* If the btree was already opened, the configuration we just got must agree. */
    if (F_ISSET(session->dhandle, WT_DHANDLE_OPEN)) {
        btree = S2BT(session);
        WT_ASSERT(session, btree_id == btree->id && page_log == btree->page_log);

        /*
         * Closing the handle of a table that was never checkpointed loses the data it holds, so
         * refuse the drop as a regular table holding uncheckpointed data would.
         */
        if (__wt_atomic_load_uint64_relaxed(&btree->min_unpublished_durable_ts) != WT_TS_NONE) {
            WT_STAT_CONN_INCR(session, disagg_drop_refused_unpublished_data);
            WT_ERR_SUB(session, EBUSY, WT_DIRTY_DATA,
              "the table has unpublished data and must be checkpointed before it can be dropped");
        }
    }

    if (page_log == NULL)
        WT_ERR(ENOTSUP);

    if (page_log->pl_trim_table == NULL) {
        __wt_verbose_warning(session, WT_VERB_DISAGGREGATED_STORAGE, "%s",
          "Trim table is not supported by the current PALI implementation");
        ret = 0;
        goto err;
    }

    /*
     * The trim request must be performed before removing entries from metadata table. Otherwise
     * there may be orphaned tables.
     *
     * FIXME-WT-16527: Set start LSN once implemented.
     */
    WT_ERR(page_log->pl_trim_table(page_log, &session->iface, btree_id, 0, NULL));

err:
    __wt_free(session, config);
    WT_TRET(__wt_session_release_dhandle(session));
    return (ret);
}
/*
 * __drop_layered --
 *     WT_SESSION::drop for a layered table.
 */
static int
__drop_layered(
  WT_SESSION_IMPL *session, const char *uri, bool force, const char *cfg[], bool check_visibility)
{
    WT_DECL_ITEM(ingest_uri_buf);
    WT_DECL_ITEM(stable_uri_buf);
    WT_DECL_RET;
    const char *ingest_uri, *stable_uri, *tablename;

    WT_UNUSED(force);

    WT_ASSERT(session, WT_PREFIX_MATCH(uri, "layered:"));

    WT_RET(__wt_scr_alloc(session, 0, &ingest_uri_buf));
    WT_ERR(__wt_scr_alloc(session, 0, &stable_uri_buf));

    tablename = uri;
    WT_PREFIX_SKIP_REQUIRED(session, tablename, "layered:");
    WT_ERR(__wt_buf_fmt(session, ingest_uri_buf, "file:%s.wt_ingest", tablename));
    ingest_uri = ingest_uri_buf->data;
    WT_ERR(__wt_buf_fmt(session, stable_uri_buf, "file:%s.wt_stable", tablename));
    stable_uri = stable_uri_buf->data;

    /*
     * Only the leader can issue a trim command, and only for a constituent that exists: a table
     * created after the step-down timestamp was set has no stable pages to trim. The schema lock
     * held here serializes the timestamp, making the relaxed loads safe.
     */
    if (__wt_atomic_load_bool_relaxed(&S2C(session)->layered_table_manager.leader)) {
        WT_ERR_ERROR_OK(__drop_issue_trim(session, stable_uri), ENOENT, true);
        if (WT_CHECK_AND_RESET(ret, ENOENT) &&
          __wt_atomic_load_uint64_relaxed(&S2C(session)->txn_global.step_down_timestamp) ==
            WT_TS_NONE)
            WT_ERR_MSG(session, ENOENT,
              "stable constituent \"%s\" not found when dropping \"%s\" on leader", stable_uri,
              uri);
    }

    /*
     * Drop the layered table constituents. The stable table may not exist locally: a follower never
     * creates one, and neither does a leader for a table created after the step-down timestamp was
     * set. Either way the shared metadata removal is handled by the enqueued REMOVE operation. A
     * leader outside that window always has the constituent, so treat ENOENT as an error there.
     */
    WT_ERR_ERROR_OK(__wt_schema_drop(session, stable_uri, cfg, check_visibility), ENOENT, true);
    if (WT_CHECK_AND_RESET(ret, ENOENT) &&
      __wt_atomic_load_bool_relaxed(&S2C(session)->layered_table_manager.leader) &&
      __wt_atomic_load_uint64_relaxed(&S2C(session)->txn_global.step_down_timestamp) == WT_TS_NONE)
        WT_ERR_MSG(session, ENOENT,
          "stable constituent \"%s\" not found when dropping \"%s\" on leader", stable_uri, uri);
    /*
     * Checkpoint pickup defers ingest creation until first access, so dropping an untouched layered
     * table must tolerate missing ingest metadata.
     */
    WT_ERR_ERROR_OK(__wt_schema_drop(session, ingest_uri, cfg, check_visibility), ENOENT, true);

    /* Now drop the top-level table. */
    WT_WITH_HANDLE_LIST_WRITE_LOCK(
      session, ret = __wt_conn_dhandle_close_all(session, uri, true, true, check_visibility));
    WT_ERR(ret);
    WT_ERR(__wt_metadata_remove(session, uri));

    /*
     * No need for a meta track drop, since the top-level table has no underlying files to remove.
     */

    /*
     * Remove the associated entries from the shared metadata table. A create that was never
     * published left nothing there, so dequeue it instead. The queue entry is outside metadata
     * tracking, so enqueue it only after the local drop can no longer fail. Should the enqueue
     * itself fail, metadata tracking unrolls the local drop, keeping both sides consistent.
     */
    if (__wt_disagg_table_last_unpublished_op(session, tablename) == WT_SHARED_METADATA_CREATE)
        __wt_disagg_cancel_unpublished_op(session, tablename, WT_SHARED_METADATA_CREATE);
    else {
        WT_SAVE_DHANDLE(session,
          ret = __wt_disagg_enqueue_metadata_operation(session, stable_uri, tablename,
            WT_SHARED_METADATA_REMOVE, WT_SCHEMA_EPOCH_UNPUBLISHED, true, NULL, NULL));
        WT_ERR(ret);
    }

err:
    __wt_scr_free(session, &ingest_uri_buf);
    __wt_scr_free(session, &stable_uri_buf);

    return (ret);
}

/*
 * __drop_table --
 *     WT_SESSION::drop for a table.
 */
static int
__drop_table(
  WT_SESSION_IMPL *session, const char *uri, bool force, const char *cfg[], bool check_visibility)
{
    WT_COLGROUP *colgroup;
    WT_DECL_ITEM(file_uri_buf);
    WT_DECL_RET;
    WT_INDEX *idx;
    WT_TABLE *table;
    u_int i;
    const char *name;
    bool tracked;

    WT_ASSERT(session, FLD_ISSET(session->lock_flags, WT_SESSION_LOCKED_TABLE_WRITE));

    name = uri;
    table = NULL;
    tracked = false;
    WT_ERR(__wt_scr_alloc(session, 0, &file_uri_buf));

    WT_PREFIX_SKIP_REQUIRED(session, name, "table:");

    /*
     * Open the table so we can drop its column groups and indexes.
     *
     * FIXME-WT-13812: Investigate table locking during session->drop Ideally we would keep the
     * table locked exclusive across the drop, but for now we rely on the global table lock to
     * prevent the table being reopened while it is being dropped.
     *
     * Temporarily getting the table exclusively serves the purpose of ensuring that cursors on the
     * table that are already open must at least be closed before this call proceeds.
     */
    ret = __wt_schema_get_table_uri(session, uri, true, WT_DHANDLE_EXCLUSIVE, &table);
    if (ret == EBUSY)
        WT_ERR_SUB(session, ret, WT_CONFLICT_DHANDLE, WT_CONFLICT_DHANDLE_MSG);
    WT_ERR(ret);
    WT_ERR(__wti_schema_release_table_gen(session, &table, true));
    WT_ERR(__wt_schema_get_table_uri(session, uri, true, 0, &table));

    if (force && !table->is_simple) {
        __wt_verbose_warning(session, WT_VERB_HANDLEOPS,
          "ENOTSUP: drop table with force=true is not supported for complex tables. uri=%s", uri);
        WT_ERR(ENOTSUP);
    }

    WT_ERR(__wt_buf_fmt(session, file_uri_buf, "file:%s.wt", name));

    /*
     * In a crash, it is possible for the file metadata entry to exist even though the colgroup was
     * not created completely. In such a scenario, drop the file to keep the metadata consistent.
     *
     * FIXME-WT-16146: Add capability for cleaning up incomplete complex tables.
     */
    if (!table->cg_complete && table->is_simple)
        WT_ERR(__wt_schema_drop(session, file_uri_buf->data, cfg, check_visibility));

    /* Drop the column groups. */
    for (i = 0; i < WT_COLGROUPS(table); i++) {
        if ((colgroup = table->cgroups[i]) == NULL)
            continue;
        /*
         * Drop the column group before updating the metadata to avoid the metadata for the table
         * becoming inconsistent if we can't get exclusive access.
         */
        WT_ERR(__wt_schema_drop(session, colgroup->source, cfg, check_visibility));
        WT_ERR(__wt_metadata_remove(session, colgroup->name));
    }

    __wti_debug_crash_if_flag_set(session, WT_CONN_DEBUG_CRASH_POINT_AFTER_DROP_COLGROUP,
      "after dropping a colgroup entry from table", uri);

    /* Drop the indices. */
    WT_ERR(__wt_schema_open_indices(session, table));
    for (i = 0; i < table->nindices; i++) {
        if ((idx = table->indices[i]) == NULL)
            continue;
        /*
         * Drop the index before updating the metadata to avoid the metadata for the table becoming
         * inconsistent if we can't get exclusive access.
         */
        WT_ERR(__wt_schema_drop(session, idx->source, cfg, check_visibility));
        WT_ERR(__wt_metadata_remove(session, idx->name));
    }

    /* Make sure the table data handle is closed. */
    WT_ERR(__wti_schema_release_table_gen(session, &table, true));
    WT_ERR(__wt_schema_get_table_uri(session, uri, true, WT_DHANDLE_EXCLUSIVE, &table));
    F_SET(&table->iface, WT_DHANDLE_DISCARD);
    if (WT_META_TRACKING(session)) {
        WT_WITH_DHANDLE(session, &table->iface, ret = __wt_meta_track_handle_lock(session, false));
        WT_ERR(ret);
        tracked = true;
    }

    /* Remove the metadata entry (ignore missing items). */
    WT_ERR(__wt_metadata_remove(session, uri));

err:
    __wt_scr_free(session, &file_uri_buf);
    if (!tracked)
        WT_TRET(__wt_schema_release_table(session, &table));
    return (ret);
}

/*
 * __schema_drop --
 *     Process a WT_SESSION::drop operation for all supported types.
 */
static int
__schema_drop(WT_SESSION_IMPL *session, const char *uri, const char *cfg[], bool check_visibility)
{
    WT_CONFIG_ITEM cval;
    WT_DATA_SOURCE *dsrc;
    WT_DECL_RET;
    bool force;

    WT_RET(__wt_config_gets_def(session, cfg, "force", 0, &cval));
    force = cval.val != 0;

    WT_RET(__wt_meta_track_on(session));

    /* Paranoia: clear any handle from our caller. */
    WT_DHANDLE_CLEAR(session);

    if (WT_PREFIX_MATCH(uri, "colgroup:"))
        ret = __drop_colgroup(session, uri, force, cfg, check_visibility);
    else if (WT_PREFIX_MATCH(uri, "file:"))
        ret = __drop_file(session, uri, force, cfg, check_visibility);
    else if (WT_PREFIX_MATCH(uri, "index:"))
        ret = __drop_index(session, uri, force, cfg, check_visibility);
    else if (WT_PREFIX_MATCH(uri, "layered:"))
        ret = __drop_layered(session, uri, force, cfg, check_visibility);
    else if (WT_PREFIX_MATCH(uri, "table:"))
        ret = __drop_table(session, uri, force, cfg, check_visibility);
    else if ((dsrc = __wt_schema_get_source(session, uri)) != NULL)
        ret = dsrc->drop == NULL ? __wt_object_unsupported(session, uri) :
                                   dsrc->drop(dsrc, &session->iface, uri, (WT_CONFIG_ARG *)cfg);
    else
        ret = __wt_bad_object_type(session, uri);

    /*
     * Map WT_NOTFOUND to ENOENT, based on the assumption WT_NOTFOUND means there was no metadata
     * entry. Map ENOENT to zero if force is set.
     */
    if (ret == WT_NOTFOUND || ret == ENOENT)
        ret = force ? 0 : ENOENT;

    /*
     * FIXME-WT-16215: During recovery (including partial backup restore), the meta tracking has not
     * been initialized yet. We don't need to use meta tracking as recovery must end with a
     * checkpoint to syncs all files.
     */
    bool need_sync = !F_ISSET(S2C(session), WT_CONN_BACKUP_PARTIAL_RESTORE | WT_CONN_RECOVERING);
    WT_TRET(__wt_meta_track_off(session, need_sync, ret != 0));
    return (ret);
}

/*
 * __drop_pending_transfer --
 *     Hand the internal session's pending removals to the caller, which removes the files after its
 *     locks are released.
 */
static void
__drop_pending_transfer(WT_SESSION_IMPL *session, WT_SESSION_IMPL *int_session)
{
    TAILQ_CONCAT(&session->drop_pending, &int_session->drop_pending, q);
}

/*
 * __wt_drop_pending_free --
 *     Free a pending removal entry.
 */
void
__wt_drop_pending_free(WT_SESSION_IMPL *session, WT_DROP_PENDING *dp)
{
    __wt_free(session, dp->name);
    __wt_free(session, dp);
}

/*
 * __wt_drop_pending_apply --
 *     Remove the files this session's committed drops renamed. The drop calls this right after
 *     releasing its locks, so the list is normally empty by session close, whose call releases
 *     anything a caller left behind. The metadata is already durable, so failures are logged rather
 *     than returned.
 */
void
__wt_drop_pending_apply(WT_SESSION_IMPL *session)
{
    WT_DECL_RET;
    WT_DROP_PENDING *dp;

    while ((dp = TAILQ_FIRST(&session->drop_pending)) != NULL) {
        TAILQ_REMOVE(&session->drop_pending, dp, q);

        while (FLD_ISSET(S2C(session)->timing_stress_flags, WT_TIMING_STRESS_DROP_DEFERRED_HOLD))
            __wt_sleep(0, 10 * WT_THOUSAND);

        if ((ret = __wt_fs_remove(session, dp->name, false, false)) != 0)
            __wt_err(session, ret, "remove dropped file %s", dp->name);

        WT_STAT_CONN_DECR(session, session_table_drop_deferred);
        WT_STAT_CONN_INCR(session, session_table_drop_deferred_applied);
        __wt_drop_pending_free(session, dp);
    }
}

/*
 * __wt_schema_drop --
 *     Process a WT_SESSION::drop operation for all supported types.
 */
int
__wt_schema_drop(
  WT_SESSION_IMPL *session, const char *uri, const char *cfg[], bool check_visibility)
{
    WT_DECL_RET;
    WT_SESSION_IMPL *int_session;

    /*
     * We should be calling this function with the schema lock, but we cannot verify it here because
     * we can re-enter this function with the internal session. If we get here using the internal
     * session, we cannot check whether we own the lock, as it would be locked by the outer session.
     * We can thus only check whether the lock is acquired, as opposed to, whether the lock is
     * acquired by us.
     */
    WT_ASSERT(session, __wt_spin_locked(session, &S2C(session)->schema_lock));

    WT_ASSERT_NO_SCHEMA_OP_DURING_STEP_UP(session);

    WT_RET(__wti_schema_internal_session(session, &int_session));
    ret = __schema_drop(int_session, uri, cfg, check_visibility);
    if (int_session != session)
        __drop_pending_transfer(session, int_session);
    WT_TRET(__wti_schema_session_release(session, int_session));
    return (ret);
}
