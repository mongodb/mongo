/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

/* Schema epoch messages are nested under disaggregated storage. */
#define WT_VERB_SCHEMA_EPOCH_DISAGG \
    WT_DECL_VERBOSE_MULTI_CATEGORY( \
      ((WT_VERBOSE_CATEGORY[]){WT_VERB_SCHEMA_EPOCH, WT_VERB_DISAGGREGATED_STORAGE}))

/* The maximum queued operations logged for one table. */
#define WT_DISAGG_QUEUE_LOG_MAX 16

static void __disagg_shared_metadata_queue_clear(WT_SESSION_IMPL *session);

/*
 * __layered_file_config_from_ingest --
 *     Build a file configuration from the ingest constituent's metadata. Exclude the file ID and
 *     checkpoint state because the stable constituent gets its own.
 */
static int
__layered_file_config_from_ingest(
  WT_SESSION_IMPL *session, const char *layered_cfg, char **file_cfgp)
{
    WT_DECL_RET;
    char *ingest_meta = NULL;
    *file_cfgp = NULL;

    /* Determine the ingest URI. */
    WT_DECL_ITEM(ingest_uri);
    WT_ERR(__wt_scr_alloc(session, 0, &ingest_uri));

    WT_CONFIG_ITEM cval;
    WT_ERR(__wt_config_getones(session, layered_cfg, "ingest", &cval));
    WT_ERR(__wt_buf_fmt(session, ingest_uri, "%.*s", (int)cval.len, cval.str));

    /* Read the metadata for that ingest URI. */
    WT_ERR(__wt_metadata_search(session, ingest_uri->data, &ingest_meta));

    /* Use ingest metadata values where available and file configuration defaults otherwise. */
    const char *cfg[3];
    cfg[0] = WT_CONFIG_BASE(session, file_config);
    cfg[1] = ingest_meta;
    cfg[2] = NULL;
    WT_ERR(__wt_config_collapse(session, cfg, file_cfgp));

err:
    __wt_free(session, ingest_meta);
    __wt_scr_free(session, &ingest_uri);
    return (ret);
}

/*
 * __layered_stable_page_log_config --
 *     Build the page log portion of the stable constituent's configuration.
 */
static int
__layered_stable_page_log_config(
  WT_SESSION_IMPL *session, const char *layered_cfg, char **page_log_cfgp)
{
    WT_DECL_RET;
    *page_log_cfgp = NULL;

    WT_DECL_ITEM(buf);
    WT_ERR(__wt_scr_alloc(session, 0, &buf));

    /*
     * Read the page_log field from the layered metadata, if present.
     *
     * FIXME-WT-18475: page_log can be absent because table-level disaggregated settings replace
     * connection-level settings. Remove the WT_NOTFOUND handling when this absence is resolved.
     */
    WT_CONFIG_ITEM cval;
    WT_ERR_NOTFOUND_OK(
      __wt_config_getones(session, layered_cfg, "disaggregated.page_log", &cval), true);

    if (ret != 0 || cval.len == 0) {
        /* Fall back to the connection's page log. */
        const char *conn_page_log = S2C(session)->disaggregated_storage.page_log;
        cval.str = conn_page_log == NULL ? "" : conn_page_log;
        cval.len = strlen(cval.str);
    }

    /* Format the selected page log for the final configuration. */
    WT_ERR(__wt_buf_fmt(session, buf, "disaggregated=(page_log=%.*s)", (int)cval.len, cval.str));
    WT_ERR(__wt_strndup(session, buf->data, buf->size, page_log_cfgp));

err:
    __wt_scr_free(session, &buf);
    return (ret);
}

/*
 * __layered_stable_config_from_ingest --
 *     Build the stable constituent's configuration by adding stable-specific settings to the file
 *     configuration derived from the ingest constituent.
 */
static int
__layered_stable_config_from_ingest(
  WT_SESSION_IMPL *session, const char *layered_cfg, const char **stable_cfgp)
{
    WT_DECL_RET;
    char *ingest_file_cfg = NULL, *page_log_cfg = NULL;
    *stable_cfgp = NULL;

    WT_ERR(__layered_file_config_from_ingest(session, layered_cfg, &ingest_file_cfg));
    WT_ERR(__layered_stable_page_log_config(session, layered_cfg, &page_log_cfg));

    /*
     * Apply the stable constituent's settings. Merge nested fields so setting page_log preserves
     * sibling settings such as storage_tier.
     */
    const char *cfg[4];
    cfg[0] = ingest_file_cfg;
    cfg[1] = "block_manager=disagg,in_memory=false,log=(enabled=false)";
    cfg[2] = page_log_cfg;
    cfg[3] = NULL;
    WT_ERR(__wt_config_merge(session, cfg, NULL, stable_cfgp));

err:
    __wt_free(session, ingest_file_cfg);
    __wt_free(session, page_log_cfg);
    return (ret);
}

/*
 * __wt_disagg_check_stable_config --
 *     Check that a stable constituent's settings were preserved.
 */
int
__wt_disagg_check_stable_config(WT_SESSION_IMPL *session, const char *uri, const char *config)
{
    /* block_manager != disagg is the clearest sign that settings were stripped. */
    WT_CONFIG_ITEM cval;
    if (__wt_config_getones(session, config, "block_manager", &cval) != 0)
        WT_RET_MSG(session, EINVAL,
          "Stable settings for \"%s\" stripped: missing or malformed block_manager", uri);

    if (!WT_CONFIG_LIT_MATCH("disagg", cval))
        WT_RET_MSG(session, EINVAL,
          "Stable settings for \"%s\" stripped: block_manager=\"%.*s\" (expected disagg)", uri,
          (int)cval.len, cval.str);

    return (0);
}

/*
 * __layered_create_missing_stable_table --
 *     Create a missing stable table, using the caller-provided configuration or deriving one from
 *     the ingest constituent.
 */
static int
__layered_create_missing_stable_table(
  WT_SESSION_IMPL *session, const char *uri, const char *layered_cfg, const char *stable_create_cfg)
{
    WT_DECL_RET;
    const char *config, *derived_config = NULL;

    config = stable_create_cfg;

    /*
     * Step-up without schema epochs clears the queue that carries stable_create_cfg. Derive the
     * configuration from ingest metadata instead.
     */
    if (config == NULL) {
        WT_RET(__layered_stable_config_from_ingest(session, layered_cfg, &derived_config));
        config = derived_config; /* config now points to locally allocated memory. */
    }

    WT_ERR(__wt_disagg_check_stable_config(session, uri, config));
    WT_WITH_SCHEMA_LOCK(session, ret = __wt_schema_create(session, uri, config));

err:
    __wt_free(session, derived_config);
    return (ret);
}

/*
 * __disagg_btree_stamp_create_epoch_internal --
 *     Record the epoch on the table's stable btree when it is resident and open. The caller holds
 *     the handle list lock.
 */
static void
__disagg_btree_stamp_create_epoch_internal(
  WT_SESSION_IMPL *session, const char *stable_uri, wt_timestamp_t schema_epoch)
{
    if (__wt_conn_dhandle_find(session, stable_uri, NULL) == 0 &&
      F_ISSET(session->dhandle, WT_DHANDLE_OPEN))
        __wt_atomic_store_uint64_relaxed(&S2BT(session)->create_schema_epoch, schema_epoch);
}

/*
 * __disagg_btree_stamp_create_epoch --
 *     Record a table's published create epoch on its stable btree, so the checkpoint publish check
 *     reads a field instead of scanning the queue. Only an open handle is stamped: elsewhere the
 *     constituent does not exist yet, and the step-up that creates it records the epoch instead.
 */
static void
__disagg_btree_stamp_create_epoch(
  WT_SESSION_IMPL *session, const char *stable_uri, wt_timestamp_t schema_epoch)
{
    WT_ASSERT_SPINLOCK_OWNED(session, &S2C(session)->schema_lock);

    WT_SAVE_DHANDLE(session,
      WT_WITH_HANDLE_LIST_READ_LOCK(
        session, __disagg_btree_stamp_create_epoch_internal(session, stable_uri, schema_epoch)));
}

/*
 * __layered_create_missing_stable_tables_legacy --
 *     Create missing stable tables in cases we don't use schema epochs. Note that this is
 *     best-effort and is not able to handle all cases of operation interleaving.
 */
static int
__layered_create_missing_stable_tables_legacy(WT_SESSION_IMPL *session, uint64_t *countp)
{
    WT_CONFIG_ITEM cval;
    WT_CURSOR *cursor_check, *cursor_scan;
    WT_DECL_RET;
    char *stable_uri;
    const char *layered_uri, *layered_cfg;

    cursor_check = cursor_scan = NULL;
    stable_uri = NULL;

    WT_ASSERT_SPINLOCK_OWNED(session, &S2C(session)->schema_lock);

    /*
     * Clear all existing queue entries: the legacy path rebuilds shared metadata by scanning local
     * metadata directly rather than replaying queue entries, so stale entries (e.g. those enqueued
     * on the follower when the stable constituent did not yet exist) must be cleared before new
     * entries are added below.
     */
    __disagg_shared_metadata_queue_clear(session);

    WT_ERR(__wt_metadata_cursor(session, &cursor_check));
    WT_ERR(__wt_metadata_cursor(session, &cursor_scan));

    cursor_scan->set_key(cursor_scan, "layered:");
    WT_ERR(cursor_scan->bound(cursor_scan, "bound=lower"));
    while ((ret = cursor_scan->next(cursor_scan)) == 0) {
        WT_ERR(cursor_scan->get_key(cursor_scan, &layered_uri));
        WT_ERR(cursor_scan->get_value(cursor_scan, &layered_cfg));
        if (!WT_PREFIX_MATCH(layered_uri, "layered:"))
            break;

        /* Extract the stable URI. */
        WT_ERR(__wt_config_getones(session, layered_cfg, "stable", &cval));
        WT_ERR(__wt_strndup(session, cval.str, cval.len, &stable_uri));

        /* Check if the URI exists. */
        cursor_check->set_key(cursor_check, stable_uri);
        WT_ERR_NOTFOUND_OK(cursor_check->search(cursor_check), true);

        /*
         * Create the stable table if it does not exist: We must have picked up a checkpoint with a
         * new table.
         */
        if (ret == WT_NOTFOUND) {
            WT_ERR_MSG_CHK(session,
              __layered_create_missing_stable_table(session, stable_uri, layered_cfg, NULL),
              "Failed to create missing stable table \"%s\" from \"%s\"", stable_uri, layered_cfg);

            /*
             * Enqueue a metadata operation for creating the table. The schema epoch value does not
             * matter, because we can get here only if we are not using schema epochs.
             */
            WT_ERR(__wt_disagg_enqueue_metadata_operation(session, stable_uri,
              layered_uri + strlen("layered:"), WT_SHARED_METADATA_CREATE,
              WT_SCHEMA_EPOCH_UNPUBLISHED, true, NULL, NULL));
            ++(*countp);
            __wt_verbose_debug2(session, WT_VERB_DISAGGREGATED_STORAGE,
              "Created missing stable table \"%s\" from \"%s\"", stable_uri, layered_uri);
        }

        __wt_free(session, stable_uri);
    }
    WT_ERR_NOTFOUND_OK(ret, false);

err:
    __wt_free(session, stable_uri);
    WT_TRET(__wt_metadata_cursor_release(session, &cursor_check));
    WT_TRET(__wt_metadata_cursor_release(session, &cursor_scan));
    return (ret);
}

/*
 * __layered_create_has_following_remove --
 *     Return true if there is a REMOVE entry for the same URI after the given CREATE entry in the
 *     shared metadata queue.
 */
static bool
__layered_create_has_following_remove(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *create_entry)
{
    WT_DISAGG_METADATA_OP *entry;

    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_next(create_entry); entry != NULL;
      entry = __wt_disagg_shared_metadata_queue_next(entry)) {
        if (entry->metadata_op == WT_SHARED_METADATA_REMOVE &&
          strcmp(entry->stable_uri, create_entry->stable_uri) == 0) {
            /*
             * Assert queue ordering: the REMOVE must be at the same or later epoch as the CREATE. A
             * REMOVE at an earlier epoch than the CREATE is a bug in the queue.
             */
            WT_ASSERT(session, entry->schema_epoch >= create_entry->schema_epoch);
            return (true);
        }
    }
    return (false);
}

/*
 * __layered_create_missing_stable_tables_helper --
 *     Create missing stable tables.
 */
static int
__layered_create_missing_stable_tables_helper(WT_SESSION_IMPL *session, uint64_t *countp)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_DISAGG_METADATA_OP *entry;
    wt_timestamp_t last_ckpt_epoch;

    conn = S2C(session);

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->schema_lock);

    /*
     * Use the legacy method whenever this node is not gating schema operations. A checkpoint can
     * still carry an epoch while the application has stopped setting one, and such a node rebuilds
     * from its local metadata like any legacy node.
     */
    if (__wt_get_stable_disaggregated_schema_epoch(session) == WT_SCHEMA_EPOCH_NONE)
        return (__layered_create_missing_stable_tables_legacy(session, countp));

    last_ckpt_epoch =
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.last_ckpt_disaggregated_schema_epoch);
    WT_UNUSED(last_ckpt_epoch); /* Only read by the assertion below. */

    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL;
      entry = __wt_disagg_shared_metadata_queue_next(entry)) {

        /*
         * Entries at or below the last checkpoint's epoch should have been pruned. When no
         * checkpoint has written an epoch yet the bound is zero and the assertion still holds:
         * published entries always carry a nonzero epoch and unpublished ones the maximum.
         */
        WT_ASSERT(session, entry->schema_epoch > last_ckpt_epoch);

        if (entry->metadata_op != WT_SHARED_METADATA_CREATE)
            continue;

        WT_ASSERT(session, entry->layered_value != NULL);
        WT_ASSERT(session, entry->stable_uri != NULL);
        WT_ASSERT(session, WT_PREFIX_MATCH(entry->stable_uri, "file:"));

        /* Check if the table was dropped. */
        if (__layered_create_has_following_remove(session, entry)) {
            __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
              "Skip creating missing stable table \"%s\" with schema epoch %" PRIu64
              " from layered config \"%s\" since it is being dropped",
              entry->stable_uri, entry->schema_epoch, entry->layered_value);
            continue;
        }

        /* The table hasn't been dropped, so create it. */
        WT_ERR_MSG_CHK(session,
          __layered_create_missing_stable_table(
            session, entry->stable_uri, entry->layered_value, entry->stable_create_config),
          "Failed to create missing stable table \"%s\" with schema epoch %" PRIu64
          " from layered config \"%s\"",
          entry->stable_uri, entry->schema_epoch, entry->layered_value);
        ++(*countp);
        __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
          "Created missing stable table \"%s\" with schema epoch %" PRIu64 " from \"%s\"",
          entry->stable_uri, entry->schema_epoch, entry->layered_value);

        /*
         * An entry published before this node stepped up never passes through the publish call, so
         * stamp the recreated btree here.
         */
        if (entry->schema_epoch != WT_SCHEMA_EPOCH_UNPUBLISHED)
            __disagg_btree_stamp_create_epoch(session, entry->stable_uri, entry->schema_epoch);

        /*
         * Populate the stable value from local metadata so the queue entry can flush it to the
         * shared metadata table at the next checkpoint. This is needed when the create happened on
         * a follower (where the stable constituent is absent), so the value was not captured at
         * enqueue time.
         */
        if (entry->stable_value == NULL)
            WT_ERR_MSG_CHK(session,
              __wt_metadata_search(session, entry->stable_uri, &entry->stable_value),
              "Failed to read stable table metadata \"%s\"", entry->stable_uri);
    }

err:
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    return (ret);
}

/*
 * __layered_create_missing_stable_tables --
 *     Create missing stable tables.
 */
static int
__layered_create_missing_stable_tables(WT_SESSION_IMPL *session)
{
    WT_DECL_RET;
    uint64_t count, time_start, time_stop;

    count = 0;
    time_start = __wt_clock(session);
    WT_WITH_SCHEMA_LOCK(
      session, ret = __layered_create_missing_stable_tables_helper(session, &count));
    time_stop = __wt_clock(session);

    WT_STAT_CONN_SET(
      session, disagg_step_up_missing_stable_create_time, WT_CLOCKDIFF_MS(time_stop, time_start));
    WT_STAT_CONN_SET(session, disagg_step_up_missing_stable_tables_created, count);
    __wt_verbose_debug1(session, WT_VERB_DISAGGREGATED_STORAGE,
      "Step up created %" PRIu64 " missing stable tables in %" PRIu64 " milliseconds", count,
      WT_CLOCKDIFF_MS(time_stop, time_start));
    return (ret);
}

/*
 * __wt_disagg_set_database_size --
 *     Set the database size in disaggregated storage.
 */
void
__wt_disagg_set_database_size(WT_SESSION_IMPL *session, uint64_t database_size)
{
    S2C(session)->disaggregated_storage.database_size = database_size;
    WT_STAT_CONN_SET(session, disagg_database_size, database_size);
}

/*
 * __disagg_shared_metadata_queue_free --
 *     Free an entry in the update metadata queue.
 */
static void
__disagg_shared_metadata_queue_free(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP **entry)
{
    if (*entry == NULL)
        return;
    __wt_free(session, (*entry)->stable_uri);
    __wt_free(session, (*entry)->table_name);
    __wt_free(session, (*entry)->colgroup_value);
    __wt_free(session, (*entry)->layered_value);
    __wt_free(session, (*entry)->stable_value);
    __wt_free(session, (*entry)->table_value);
    __wt_free(session, (*entry)->stable_create_config);
    __wt_free(session, *entry);
    *entry = NULL;
}

/*
 * __disagg_queue_bucket --
 *     Return the bucket index for a table name.
 */
static WT_INLINE uint64_t
__disagg_queue_bucket(WT_DISAGGREGATED_STORAGE *disagg, const char *table_name)
{
    return (__wt_hash_city64(table_name, strlen(table_name)) % disagg->shared_metadata_hash_slots);
}

/*
 * __disagg_queue_index_insert_newest --
 *     Link an entry at the head of its bucket: enqueue appends to the queue, so this makes it the
 *     newest entry for its table name.
 */
static void
__disagg_queue_index_insert_newest(WT_DISAGGREGATED_STORAGE *disagg, WT_DISAGG_METADATA_OP *entry)
{
    uint64_t bucket;

    bucket = __disagg_queue_bucket(disagg, entry->table_name);
    entry->down = disagg->shared_metadata_hash[bucket];
    disagg->shared_metadata_hash[bucket] = entry;
}

/*
 * __disagg_queue_index_insert_oldest --
 *     Link an entry at the tail of its bucket. Entries restored to the head of the queue are older
 *     than everything already indexed and must not displace newer entries.
 */
static void
__disagg_queue_index_insert_oldest(WT_DISAGGREGATED_STORAGE *disagg, WT_DISAGG_METADATA_OP *entry)
{
    WT_DISAGG_METADATA_OP **p;
    uint64_t bucket;

    bucket = __disagg_queue_bucket(disagg, entry->table_name);
    p = &disagg->shared_metadata_hash[bucket];
    while (*p != NULL)
        p = &(*p)->down;
    entry->down = NULL;
    *p = entry;
}

/*
 * __disagg_queue_index_remove --
 *     Unlink an entry from its bucket.
 */
static void
__disagg_queue_index_remove(
  WT_SESSION_IMPL *session, WT_DISAGGREGATED_STORAGE *disagg, WT_DISAGG_METADATA_OP *entry)
{
    WT_DISAGG_METADATA_OP **p;
    uint64_t bucket;

    bucket = __disagg_queue_bucket(disagg, entry->table_name);
    p = &disagg->shared_metadata_hash[bucket];
    while (*p != NULL && *p != entry)
        p = &(*p)->down;
    WT_ASSERT(session, *p == entry);
    if (*p == entry) {
        *p = entry->down;
        entry->down = NULL;
    }
}

/*
 * __disagg_shared_metadata_queue_append --
 *     Append an entry to the shared metadata queue and index it.
 */
static void
__disagg_shared_metadata_queue_append(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry)
{
    WT_DISAGGREGATED_STORAGE *disagg;

    disagg = &S2C(session)->disaggregated_storage;
    WT_ASSERT_SPINLOCK_OWNED(session, &disagg->shared_metadata_queue_lock);

    TAILQ_INSERT_TAIL(&disagg->shared_metadata_qh, entry, q);
    __disagg_queue_index_insert_newest(disagg, entry);
}

/*
 * __disagg_shared_metadata_queue_insert_head --
 *     Insert an entry at the head of the shared metadata queue and index it as its bucket's oldest.
 */
static void
__disagg_shared_metadata_queue_insert_head(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry)
{
    WT_DISAGGREGATED_STORAGE *disagg;

    disagg = &S2C(session)->disaggregated_storage;
    WT_ASSERT_SPINLOCK_OWNED(session, &disagg->shared_metadata_queue_lock);

    TAILQ_INSERT_HEAD(&disagg->shared_metadata_qh, entry, q);
    __disagg_queue_index_insert_oldest(disagg, entry);
}

/*
 * __disagg_shared_metadata_queue_remove --
 *     Unlink an entry from the shared metadata queue and its table-name index.
 */
static void
__disagg_shared_metadata_queue_remove(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry)
{
    WT_DISAGGREGATED_STORAGE *disagg;

    disagg = &S2C(session)->disaggregated_storage;
    WT_ASSERT_SPINLOCK_OWNED(session, &disagg->shared_metadata_queue_lock);

    TAILQ_REMOVE(&disagg->shared_metadata_qh, entry, q);
    __disagg_queue_index_remove(session, disagg, entry);
}

/*
 * __wt_disagg_shared_metadata_queue_first --
 *     Return the oldest entry in the shared metadata queue, or NULL when it is empty.
 */
WT_DISAGG_METADATA_OP *
__wt_disagg_shared_metadata_queue_first(WT_SESSION_IMPL *session)
{
    return (TAILQ_FIRST(&S2C(session)->disaggregated_storage.shared_metadata_qh));
}

/*
 * __wt_disagg_shared_metadata_queue_next --
 *     Return the entry after the given one in time order, or NULL at the end of the queue.
 */
WT_DISAGG_METADATA_OP *
__wt_disagg_shared_metadata_queue_next(WT_DISAGG_METADATA_OP *entry)
{
    return (TAILQ_NEXT(entry, q));
}

/*
 * WT_DISAGG_SCHEMA_OPS_STATS --
 *     The creates and drops in the shared metadata queue.
 */
typedef struct {
    uint64_t awaiting_checkpoint_count;  /* Operations awaiting a checkpoint */
    uint64_t awaiting_checkpoint_oldest; /* Clock reading of the oldest awaiting a checkpoint */
    uint64_t awaiting_publish_count;     /* Operations awaiting publish */
    uint64_t awaiting_publish_oldest;    /* Clock reading of the oldest awaiting publish */
} WT_DISAGG_SCHEMA_OPS_STATS;

/* Initializer for WT_DISAGG_SCHEMA_OPS_STATS. */
#define WT_DISAGG_SCHEMA_OPS_STATS_INIT \
    {.awaiting_checkpoint_oldest = UINT64_MAX, .awaiting_publish_oldest = UINT64_MAX}

/*
 * __disagg_schema_op_uses_epochs --
 *     Return whether a queued operation is a create or drop that uses schema epochs.
 */
static WT_INLINE bool
__disagg_schema_op_uses_epochs(const WT_DISAGG_METADATA_OP *entry)
{
    return ((entry->metadata_op == WT_SHARED_METADATA_CREATE ||
              entry->metadata_op == WT_SHARED_METADATA_REMOVE) &&
      !entry->before_stable_epoch);
}

/*
 * __disagg_schema_ops_stats_add --
 *     Count a queued create or drop that uses schema epochs as awaiting publish or a checkpoint.
 */
static WT_INLINE void
__disagg_schema_ops_stats_add(
  WT_DISAGG_SCHEMA_OPS_STATS *schema_stats, const WT_DISAGG_METADATA_OP *entry)
{
    if (!__disagg_schema_op_uses_epochs(entry))
        return;

    if (entry->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED) {
        schema_stats->awaiting_publish_oldest =
          WT_MIN(schema_stats->awaiting_publish_oldest, entry->queued_time);
        ++schema_stats->awaiting_publish_count;
    } else {
        schema_stats->awaiting_checkpoint_oldest =
          WT_MIN(schema_stats->awaiting_checkpoint_oldest, entry->published_time);
        ++schema_stats->awaiting_checkpoint_count;
    }
}

/*
 * __disagg_schema_ops_stats_store --
 *     Store the schema operation counts for the statistics reader.
 */
static void
__disagg_schema_ops_stats_store(
  WT_SESSION_IMPL *session, const WT_DISAGG_SCHEMA_OPS_STATS *schema_stats)
{
    WT_DISAGGREGATED_STORAGE *disagg = &S2C(session)->disaggregated_storage;

    WT_ASSERT_SPINLOCK_OWNED(session, &disagg->shared_metadata_queue_lock);

    /* An empty state stores a zero time, as before anything was queued. */
    __wt_atomic_store_uint64_relaxed(
      &disagg->schema_awaiting_publish, schema_stats->awaiting_publish_count);
    __wt_atomic_store_uint64_relaxed(&disagg->schema_awaiting_publish_oldest,
      schema_stats->awaiting_publish_count == 0 ? 0 : schema_stats->awaiting_publish_oldest);
    __wt_atomic_store_uint64_relaxed(
      &disagg->schema_awaiting_checkpoint, schema_stats->awaiting_checkpoint_count);
    __wt_atomic_store_uint64_relaxed(&disagg->schema_awaiting_checkpoint_oldest,
      schema_stats->awaiting_checkpoint_count == 0 ? 0 : schema_stats->awaiting_checkpoint_oldest);
}

/*
 * __disagg_schema_ops_stats_load --
 *     Load the stored schema operation counts.
 */
static void
__disagg_schema_ops_stats_load(WT_SESSION_IMPL *session, WT_DISAGG_SCHEMA_OPS_STATS *schema_stats)
{
    WT_DISAGGREGATED_STORAGE *disagg = &S2C(session)->disaggregated_storage;

    schema_stats->awaiting_publish_count =
      __wt_atomic_load_uint64_relaxed(&disagg->schema_awaiting_publish);
    schema_stats->awaiting_publish_oldest = schema_stats->awaiting_publish_count == 0 ?
      UINT64_MAX :
      __wt_atomic_load_uint64_relaxed(&disagg->schema_awaiting_publish_oldest);
    schema_stats->awaiting_checkpoint_count =
      __wt_atomic_load_uint64_relaxed(&disagg->schema_awaiting_checkpoint);
    schema_stats->awaiting_checkpoint_oldest = schema_stats->awaiting_checkpoint_count == 0 ?
      UINT64_MAX :
      __wt_atomic_load_uint64_relaxed(&disagg->schema_awaiting_checkpoint_oldest);
}

/*
 * __disagg_schema_ops_stats_recount --
 *     Recount the queued creates and drops for statistics. The caller holds the queue lock.
 */
static void
__disagg_schema_ops_stats_recount(WT_SESSION_IMPL *session)
{
    WT_DISAGG_METADATA_OP *entry;
    WT_DISAGG_SCHEMA_OPS_STATS schema_stats = WT_DISAGG_SCHEMA_OPS_STATS_INIT;

    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL;
      entry = __wt_disagg_shared_metadata_queue_next(entry))
        __disagg_schema_ops_stats_add(&schema_stats, entry);
    __disagg_schema_ops_stats_store(session, &schema_stats);
}

/*
 * __wti_disagg_schema_ops_stats --
 *     Set the shared metadata queue schema operation statistics.
 */
void
__wti_disagg_schema_ops_stats(WT_SESSION_IMPL *session)
{
    WT_DISAGG_SCHEMA_OPS_STATS schema_stats;
    const uint64_t now = __wt_clock(session);

    __disagg_schema_ops_stats_load(session, &schema_stats);

    WT_STAT_CONN_SET(session, disagg_schema_awaiting_publish, schema_stats.awaiting_publish_count);
    WT_STAT_CONN_SET(session, disagg_schema_awaiting_publish_oldest,
      schema_stats.awaiting_publish_count == 0 ?
        0 :
        WT_CLOCKDIFF_SEC(now, schema_stats.awaiting_publish_oldest));
    WT_STAT_CONN_SET(
      session, disagg_schema_awaiting_checkpoint, schema_stats.awaiting_checkpoint_count);
    WT_STAT_CONN_SET(session, disagg_schema_awaiting_checkpoint_oldest,
      schema_stats.awaiting_checkpoint_count == 0 ?
        0 :
        WT_CLOCKDIFF_SEC(now, schema_stats.awaiting_checkpoint_oldest));
}

/*
 * __wti_disagg_shared_metadata_op_to_string --
 *     Convert a metadata operation to string representation.
 */
const char *
__wti_disagg_shared_metadata_op_to_string(WT_SHARED_METADATA_OP op)
{
    switch (op) {
    case WT_SHARED_METADATA_NONE:
        return ("NONE");
    case WT_SHARED_METADATA_UPDATE:
        return ("UPDATE");
    case WT_SHARED_METADATA_CREATE:
        return ("CREATE");
    case WT_SHARED_METADATA_REMOVE:
        return ("REMOVE");
    }
    return ("UNKNOWN");
}

/*
 * __disagg_save_metadata --
 *     Fetch a metadata key/value pair from the metadata table and save the value.
 */
static int
__disagg_save_metadata(WT_SESSION_IMPL *session, WT_CURSOR *md_cursor, const char *prefix,
  const char *key, char **valuep)
{
    WT_DECL_ITEM(md_key);
    WT_DECL_RET;
    const char *md_value;

    WT_ERR(__wt_scr_alloc(session, 0, &md_key));
    WT_ERR(__wt_buf_fmt(session, md_key, "%s%s", prefix, key));

    md_cursor->set_key(md_cursor, md_key->data);
    WT_ERR_NOTFOUND_OK(md_cursor->search(md_cursor), true);
    if (!WT_CHECK_AND_RESET(ret, WT_NOTFOUND)) {
        WT_ERR(md_cursor->get_value(md_cursor, &md_value));
        WT_ERR(__wt_strdup(session, md_value, valuep));
    }

err:
    __wt_scr_free(session, &md_key);
    return (ret);
}

/*
 * __wt_disagg_enqueue_metadata_operation --
 *     Enqueue a metadata operation for a given URI into the shared metadata table to be done at the
 *     next checkpoint. A caller that has already removed the local metadata passes the stable
 *     table's configuration in stable_value, since it can no longer be read from local metadata. A
 *     caller creating a table passes the stable table's create configuration in
 *     stable_create_config, so that step-up can recreate a missing stable constituent.
 */
int
__wt_disagg_enqueue_metadata_operation(WT_SESSION_IMPL *session, const char *stable_uri,
  const char *table_name, WT_SHARED_METADATA_OP metadata_op, wt_timestamp_t schema_epoch,
  bool deferred, const char *stable_value, const char *stable_create_config)
{
    WT_CONNECTION_IMPL *conn;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_DISAGG_METADATA_OP *entry;
    WT_DISAGG_SCHEMA_OPS_STATS schema_stats;

    conn = S2C(session);
    cursor = NULL;
    entry = NULL;

    /*
     * Ensure that the schema lock is held. We cannot check this via spinlock ownership, because
     * this function might be called from an internal session, while the lock was acquired by its
     * parent session.
     */
    WT_ASSERT(session, FLD_ISSET(session->lock_flags, WT_SESSION_LOCKED_SCHEMA));

    /* Allocate the entry structure. */
    WT_ERR(__wt_calloc_one(session, &entry));
    entry->metadata_op = metadata_op;
    entry->schema_epoch = schema_epoch;
    /*
     * Record which side of the step-down boundary the operation was issued on. The schema lock held
     * here serializes the boundary, making the relaxed load safe.
     */
    entry->in_step_down_window =
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_timestamp) != WT_TS_NONE;
    /*
     * A table created before the stable schema epoch is set never awaits publication. The epoch
     * cannot be unset again, so NONE here means it was NONE when the table was created.
     */
    entry->before_stable_epoch =
      __wt_get_stable_disaggregated_schema_epoch(session) == WT_SCHEMA_EPOCH_NONE;
    WT_ERR(__wt_strdup(session, stable_uri, &entry->stable_uri));
    WT_ERR(__wt_strdup(session, table_name, &entry->table_name));

    /* Get the table metadata. */
    WT_ERR(__wt_metadata_cursor(session, &cursor));

    /* Fetch the relevant data from the metadata table and save it in the entry. */
    WT_ERR(
      __disagg_save_metadata(session, cursor, "colgroup:", table_name, &entry->colgroup_value));
    WT_ERR(__disagg_save_metadata(session, cursor, "layered:", table_name, &entry->layered_value));
    WT_ERR(__disagg_save_metadata(session, cursor, "table:", table_name, &entry->table_value));
    if (stable_value != NULL)
        WT_ERR(__wt_strdup(session, stable_value, &entry->stable_value));
    else
        WT_ERR(__disagg_save_metadata(session, cursor, "", stable_uri, &entry->stable_value));
    if (stable_create_config != NULL)
        WT_ERR(__wt_strdup(session, stable_create_config, &entry->stable_create_config));

    /*
     * Schema operations (create, drop) start deferred: at the start of each checkpoint, while the
     * schema lock is held, the deferred flag is cleared on all existing entries so they are applied
     * at the end of that checkpoint. Entries enqueued after that point, including concurrent schema
     * ops, will not be processed until the following checkpoint. The one exception is the block
     * manager callback that records the new checkpointed state of each stable table: those entries
     * pass deferred=false so that the updated checkpoint metadata is written to the shared metadata
     * table in the same checkpoint.
     */
    entry->deferred = deferred;

    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "Scheduled copying disaggregated metadata for table \"%s\" (stable URI \"%s\") with %s "
      "operation to shared "
      "metadata table at next checkpoint:",
      table_name, stable_uri, __wti_disagg_shared_metadata_op_to_string(metadata_op));
    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "  colgroup: %s", entry->colgroup_value == NULL ? "<none>" : entry->colgroup_value);
    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "  layered: %s", entry->layered_value == NULL ? "<none>" : entry->layered_value);
    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "  table: %s", entry->table_value == NULL ? "<none>" : entry->table_value);
    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "  stable: %s", entry->stable_value == NULL ? "<none>" : entry->stable_value);
    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "  stable create config: %s",
      entry->stable_create_config == NULL ? "<none>" : entry->stable_create_config);

    /* Cannot fail past this point. */
    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);
#ifdef HAVE_DIAGNOSTIC
    /* A table's queued creates and removes alternate: it is never created or dropped twice. */
    if (metadata_op != WT_SHARED_METADATA_UPDATE) {
        const WT_DISAGG_METADATA_OP *latest =
          __wt_disagg_table_latest_create_remove(session, table_name);
        WT_ASSERT(session, latest == NULL || latest->metadata_op != metadata_op);
    }
#endif
    entry->queued_time = __wt_clock(session);
    __disagg_shared_metadata_queue_append(session, entry);

    /* Update schema operation stats, if applicable. */
    WT_ASSERT(session,
      metadata_op == WT_SHARED_METADATA_UPDATE || schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED);
    if (__disagg_schema_op_uses_epochs(entry)) {
        __disagg_schema_ops_stats_load(session, &schema_stats);
        __disagg_schema_ops_stats_add(&schema_stats, entry);
        __disagg_schema_ops_stats_store(session, &schema_stats);
    }
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    /* No need to free the entry structure here as it has been added to the queue. */
    entry = NULL;

err:
    __disagg_shared_metadata_queue_free(session, &entry);

    WT_TRET(__wt_metadata_cursor_release(session, &cursor));
    return (ret);
}

/*
 * __disagg_shared_metadata_queue_clear --
 *     Clear the update metadata list.
 */
static void
__disagg_shared_metadata_queue_clear(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DISAGG_METADATA_OP *entry;

    conn = S2C(session);

    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    while ((entry = __wt_disagg_shared_metadata_queue_first(session)) != NULL) {
        __disagg_shared_metadata_queue_remove(session, entry);
        __disagg_shared_metadata_queue_free(session, &entry);
    }

    __disagg_schema_ops_stats_recount(session);
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);
}

/*
 * __wti_disagg_shared_metadata_queue_prune --
 *     Prune the shared metadata queue of any entries that are older than the given checkpoint.
 */
void
__wti_disagg_shared_metadata_queue_prune(WT_SESSION_IMPL *session, wt_timestamp_t cur_schema_epoch)
{
    WT_CONNECTION_IMPL *conn;
    WT_DISAGG_METADATA_OP *entry, *tmp;

    conn = S2C(session);

    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL; entry = tmp) {
        tmp = __wt_disagg_shared_metadata_queue_next(entry);

        /*
         * When EPOCH_NONE is passed (the node is not gating schema operations), prune everything
         * unconditionally. The legacy path rebuilds stable constituents directly from local
         * metadata rather than replaying queue entries, so the queue is no longer needed.
         */
        if (cur_schema_epoch != WT_SCHEMA_EPOCH_NONE && entry->schema_epoch > cur_schema_epoch)
            continue;
        __disagg_shared_metadata_queue_remove(session, entry);
        __disagg_shared_metadata_queue_free(session, &entry);
    }

    __disagg_schema_ops_stats_recount(session);
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);
}

/*
 * __wt_disagg_table_latest_create_remove --
 *     Return the latest CREATE or REMOVE entry queued for the given table, or NULL. UPDATE entries
 *     are skipped because they do not affect whether the table exists. The caller holds the queue
 *     lock.
 */
WT_DISAGG_METADATA_OP *
__wt_disagg_table_latest_create_remove(WT_SESSION_IMPL *session, const char *table_name)
{
    WT_CONNECTION_IMPL *conn;
    WT_DISAGG_METADATA_OP *entry;
    uint64_t bucket;

    conn = S2C(session);

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    /* Buckets are newest first, so the first non-UPDATE match is the latest operation. */
    bucket = __disagg_queue_bucket(&conn->disaggregated_storage, table_name);
    for (entry = conn->disaggregated_storage.shared_metadata_hash[bucket]; entry != NULL;
      entry = entry->down)
        if (entry->metadata_op != WT_SHARED_METADATA_UPDATE &&
          strcmp(entry->table_name, table_name) == 0)
            return (entry);

    return (NULL);
}

/*
 * __wt_disagg_table_last_unpublished_op --
 *     Return the op type of the table's newest queued schema operation if it is unpublished, or
 *     WT_SHARED_METADATA_NONE if the newest operation is published or the queue is empty.
 */
WT_SHARED_METADATA_OP
__wt_disagg_table_last_unpublished_op(WT_SESSION_IMPL *session, const char *table_name)
{
    WT_CONNECTION_IMPL *conn;
    WT_DISAGG_METADATA_OP *latest;
    WT_SHARED_METADATA_OP op;

    conn = S2C(session);

    WT_ASSERT(session, FLD_ISSET(session->lock_flags, WT_SESSION_LOCKED_SCHEMA));

    if (__wt_get_stable_disaggregated_schema_epoch(session) == WT_SCHEMA_EPOCH_NONE)
        return (WT_SHARED_METADATA_NONE);

    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);
    latest = __wt_disagg_table_latest_create_remove(session, table_name);
    op = (latest != NULL && latest->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED) ?
      latest->metadata_op :
      WT_SHARED_METADATA_NONE;
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    return (op);
}

/*
 * __wt_disagg_cancel_unpublished_op --
 *     Dequeue all unpublished entries of the given op type for a table. Used when a schema
 *     operation can be dropped because neither side has reached shared metadata.
 */
void
__wt_disagg_cancel_unpublished_op(
  WT_SESSION_IMPL *session, const char *table_name, WT_SHARED_METADATA_OP op)
{
    WT_DISAGG_METADATA_OP *entry, *tmp;
    WT_DISAGGREGATED_STORAGE *disagg = &S2C(session)->disaggregated_storage;
    WT_DISAGG_SCHEMA_OPS_STATS schema_stats = WT_DISAGG_SCHEMA_OPS_STATS_INIT;

    /* The schema lock serializes this against publish stamping the queued epochs. */
    WT_ASSERT(session, FLD_ISSET(session->lock_flags, WT_SESSION_LOCKED_SCHEMA));

    __wt_spin_lock(session, &disagg->shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL; entry = tmp) {
        tmp = __wt_disagg_shared_metadata_queue_next(entry);

        if (strcmp(entry->table_name, table_name) != 0) {
            __disagg_schema_ops_stats_add(&schema_stats, entry);
            continue;
        }
        /* An unpublished table is never checkpointed, so it has no queued updates. */
        WT_ASSERT(session, entry->metadata_op != WT_SHARED_METADATA_UPDATE);
        if (entry->metadata_op == op && entry->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED) {
            __disagg_shared_metadata_queue_remove(session, entry);
            __disagg_shared_metadata_queue_free(session, &entry);
            WT_STAT_CONN_INCR(session, disagg_schema_canceled);
        } else
            __disagg_schema_ops_stats_add(&schema_stats, entry);
    }

    __disagg_schema_ops_stats_store(session, &schema_stats);
    __wt_spin_unlock(session, &disagg->shared_metadata_queue_lock);

    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "Dequeued unpublished op for table \"%s\" instead of adding its counterpart", table_name);
}

/*
 * __disagg_shared_metadata_op_helper --
 *     Perform the remove/update operation in the shared metadata table. When drop_sizep is set, a
 *     REMOVE sets it to the checkpoint size of the row it deletes, and leaves it alone when the row
 *     carries no size; the caller owns the default.
 */
static int
__disagg_shared_metadata_op_helper(WT_SESSION_IMPL *session, const char *key, const char *value,
  WT_SHARED_METADATA_OP metadata_op, uint64_t *drop_sizep)
{
    WT_CURSOR *cursor;
    WT_DECL_RET;
    uint64_t size;
    const char *cfg[] = {WT_CONFIG_BASE(session, WT_SESSION_open_cursor), "overwrite", NULL};
    const char *config;

    WT_ASSERT(session, __wt_atomic_load_bool_relaxed(&S2C(session)->layered_table_manager.leader));

    cursor = NULL;
    config = NULL;

    WT_ERR(__wt_open_cursor(session, WT_DISAGG_METADATA_URI, NULL, cfg, &cursor));
    cursor->set_key(cursor, key);

    switch (metadata_op) {
    case WT_SHARED_METADATA_NONE:
        break;
    case WT_SHARED_METADATA_REMOVE:
        /*
         * Layered tables can be created via two methods. When created with the "table:" prefix, we
         * expect metadata entries for layered, colgroup, table, and file. When created with the
         * "layered:" prefix, we expect only layered and file metadata entries.
         *
         * Since either form may appear depending on how the table was created, it is acceptable for
         * some lookups to return WT_NOTFOUND.
         *
         * Only the stable constituent carries a checkpoint size, so only that lookup asks for one.
         * Take it from the row being deleted: that is the size the metadata walk stops counting,
         * and deleting the row keeps the subtraction to one per dropped table.
         */
        if (drop_sizep != NULL) {
            WT_ERR_NOTFOUND_OK(cursor->search(cursor), true);
            if (!WT_CHECK_AND_RESET(ret, WT_NOTFOUND)) {
                WT_ERR(cursor->get_value(cursor, &config));
                WT_ERR_NOTFOUND_OK(__wt_ckpt_last_size(session, config, &size), true);
                if (!WT_CHECK_AND_RESET(ret, WT_NOTFOUND)) {
                    *drop_sizep = size;
                    __wt_verbose_debug2(session, WT_VERB_DISAGGREGATED_STORAGE,
                      "Drop size %" PRIu64 " for stable URI \"%s\"", size, key);
                }
                WT_ERR(cursor->remove(cursor));
            }
        } else
            WT_ERR_NOTFOUND_OK(cursor->remove(cursor), false);
        break;
    case WT_SHARED_METADATA_CREATE:
    case WT_SHARED_METADATA_UPDATE:
        if (value == NULL) {
            ret = 0;
            goto err;
        }

        cursor->set_value(cursor, value);
        WT_ERR(cursor->insert(cursor));
        break;
    }

    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "%s disaggregated shared metadata: key=\"%s\" value=\"%s\"",
      __wti_disagg_shared_metadata_op_to_string(metadata_op), key, value);

err:
    if (cursor != NULL)
        WT_TRET(cursor->close(cursor));
    return (ret);
}

/*
 * __disagg_shared_metadata_op --
 *     Remove/update all relevant metadata entries of a table in the shared metadata table,
 *     returning the checkpoint size a REMOVE took out of the shared metadata table.
 */
static int
__disagg_shared_metadata_op(
  WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry, uint64_t *drop_sizep)
{
    WT_DECL_ITEM(md_key);
    WT_DECL_RET;

    /* Only the stable constituent carries a size, and only a REMOVE takes one out. */
    *drop_sizep = 0;

    WT_ERR(__wt_scr_alloc(session, 0, &md_key));
    WT_ERR(__wt_buf_fmt(session, md_key, "colgroup:%s", entry->table_name));
    WT_ERR(__disagg_shared_metadata_op_helper(
      session, md_key->data, entry->colgroup_value, entry->metadata_op, NULL));

    WT_ERR(__wt_buf_fmt(session, md_key, "layered:%s", entry->table_name));
    WT_ERR(__disagg_shared_metadata_op_helper(
      session, md_key->data, entry->layered_value, entry->metadata_op, NULL));

    WT_ERR(__wt_buf_fmt(session, md_key, "table:%s", entry->table_name));
    WT_ERR(__disagg_shared_metadata_op_helper(
      session, md_key->data, entry->table_value, entry->metadata_op, NULL));

    WT_ERR(__disagg_shared_metadata_op_helper(
      session, entry->stable_uri, entry->stable_value, entry->metadata_op, drop_sizep));
err:
    __wt_scr_free(session, &md_key);
    return (ret);
}

/*
 * __disagg_handle_create_remove_pairing --
 *     Resolve a follower-side CREATE/REMOVE pair during queue processing. A CREATE with no stable
 *     value is follower-side: the stable constituent is built only on step-up, so a leader CREATE
 *     always has a stable value and is written normally. Park such a follower CREATE and return
 *     true (caller should continue); when its matching REMOVE arrives, free both and return true.
 *     Otherwise return false.
 */
static bool
__disagg_handle_create_remove_pairing(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry,
  struct __wt_disagg_shared_metadata_qh *skipped_creates)
{
    WT_DISAGG_METADATA_OP *skipped, *skipped_tmp;
    bool found;

    /*
     * A CREATE entry with no stable_value means the stable constituent was never created: step-up
     * skipped it because a DROP follows in the queue, so the table no longer exists and we have no
     * data to include in shared metadata. Park it in a local list.
     *
     * A matching REMOVE in the same checkpoint is the only valid resolution -- both epochs are
     * stable so the table was never visible to any checkpoint, and we can safely skip both entries.
     * Anything else is an API violation detected below.
     */
    if (entry->metadata_op == WT_SHARED_METADATA_CREATE && entry->stable_value == NULL) {
        __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
          "Tracking CREATE for \"%s\" with no stable value (epoch %" PRIu64
          ") for API violation detection",
          entry->stable_uri, entry->schema_epoch);
        __disagg_shared_metadata_queue_remove(session, entry);
        TAILQ_INSERT_TAIL(skipped_creates, entry, q);
        return (true);
    }

    /*
     * For a REMOVE, cancel any parked CREATE entry for the same URI. When both land in the same
     * checkpoint, the table was created and dropped before any checkpoint required it to exist, so
     * we can safely skip both without writing anything to shared metadata.
     */
    if (entry->metadata_op == WT_SHARED_METADATA_REMOVE) {
        found = false;
        TAILQ_FOREACH_SAFE(skipped, skipped_creates, q, skipped_tmp)
        {
            if (strcmp(skipped->stable_uri, entry->stable_uri) == 0) {
                TAILQ_REMOVE(skipped_creates, skipped, q);
                __disagg_shared_metadata_queue_free(session, &skipped);
                found = true;
            }
        }
        if (found) {
            __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
              "Skipping CREATE and REMOVE for \"%s\" (epoch %" PRIu64
              "): table created and dropped before any checkpoint required it to exist",
              entry->stable_uri, entry->schema_epoch);
            __disagg_shared_metadata_queue_remove(session, entry);
            __disagg_shared_metadata_queue_free(session, &entry);
            return (true);
        }
    }

    return (false);
}

/*
 * __disagg_remove_is_checkpoint_violation --
 *     Return whether a table visible at the checkpoint epoch is dropped and recreated at a future
 *     epoch. This is an API violation because the checkpoint refers to the dropped table, while the
 *     later CREATE refers to a different table with the same name.
 */
static bool
__disagg_remove_is_checkpoint_violation(
  WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry, wt_timestamp_t schema_epoch)
{
    /* Only a published drop can invalidate the checkpoint. */
    if (entry->metadata_op != WT_SHARED_METADATA_REMOVE ||
      entry->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED)
        return (false);

    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    /* Check whether a recreated table exists after considering all later operations. */
    WT_DISAGG_METADATA_OP *op;
    bool recreated = false;

    for (op = __wt_disagg_shared_metadata_queue_next(entry); op != NULL;
      op = __wt_disagg_shared_metadata_queue_next(op)) {
        if (op->deferred || strcmp(op->stable_uri, entry->stable_uri) != 0)
            continue;
        /*
         * Overwrite `recreated` each loop so a later REMOVE can cancel an earlier CREATE. Only the
         * final value matters.
         */
        recreated = op->metadata_op == WT_SHARED_METADATA_CREATE;
    }

    /* No recreated table exists, so there is no API violation. */
    if (!recreated)
        return (false);

    /* Exempt a table created and dropped entirely after the checkpoint epoch. */
    for (op = __wt_disagg_shared_metadata_queue_first(session); op != entry;
      op = __wt_disagg_shared_metadata_queue_next(op)) {
        if (op->metadata_op == WT_SHARED_METADATA_CREATE && op->schema_epoch > schema_epoch &&
          strcmp(op->stable_uri, entry->stable_uri) == 0)
            return (false);
    }

    return (true);
}

/*
 * __disagg_parked_create_drop_epoch --
 *     Return the schema epoch of the DROP that blocks a parked CREATE, or WT_SCHEMA_EPOCH_NONE when
 *     no such DROP exists.
 */
static wt_timestamp_t
__disagg_parked_create_drop_epoch(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *parked)
{
    WT_DISAGG_METADATA_OP *entry;

    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL;
      entry = __wt_disagg_shared_metadata_queue_next(entry))
        if (entry->metadata_op == WT_SHARED_METADATA_REMOVE &&
          WT_STREQ(entry->stable_uri, parked->stable_uri))
            return (entry->schema_epoch);

    return (WT_SCHEMA_EPOCH_NONE);
}

/*
 * __disagg_schema_epoch_to_string --
 *     Format a schema epoch for a message.
 */
static const char *
__disagg_schema_epoch_to_string(wt_timestamp_t schema_epoch, char *buf, size_t len)
{
    if (schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED)
        WT_IGNORE_RET(__wt_snprintf(buf, len, "<unpublished>"));
    else
        WT_IGNORE_RET(__wt_snprintf(buf, len, "%" PRIu64, schema_epoch));
    return (buf);
}

/*
 * __disagg_metadata_ops_describe --
 *     Append a description of each of a table's operations in a list, up to the logging limit, and
 *     count them all.
 */
static int
__disagg_metadata_ops_describe(WT_SESSION_IMPL *session, WT_ITEM *buf,
  struct __wt_disagg_shared_metadata_qh *ops, const char *table_name, const char *prefix,
  uint32_t *countp)
{
    WT_DISAGG_METADATA_OP *op;
    char epoch_string[WT_TS_INT_STRING_SIZE];

    TAILQ_FOREACH (op, ops, q) {
        if (!WT_STREQ(op->table_name, table_name))
            continue;
        if (++*countp > WT_DISAGG_QUEUE_LOG_MAX)
            continue;
        WT_RET(__wt_buf_catfmt(session, buf, "%s%s@%s%s%s%s%s%s", *countp == 1 ? "" : "; ",
          __wti_disagg_shared_metadata_op_to_string(op->metadata_op),
          __disagg_schema_epoch_to_string(op->schema_epoch, epoch_string, sizeof(epoch_string)),
          prefix, op->deferred ? " deferred" : "",
          op->in_step_down_window ? " in_step_down_window" : "",
          op->before_stable_epoch ? " before_stable_epoch" : "",
          op->metadata_op == WT_SHARED_METADATA_CREATE && op->stable_value == NULL ?
            " no_stable_metadata" :
            ""));
    }
    return (0);
}

/*
 * __disagg_shared_metadata_queue_log_table --
 *     Log queued operations for a given table.
 */
static void
__disagg_shared_metadata_queue_log_table(WT_SESSION_IMPL *session, const char *table_name,
  struct __wt_disagg_shared_metadata_qh *parked_creates)
{
    WT_DECL_ITEM(buf);
    WT_DECL_RET;
    uint32_t count = 0;
    WT_CONNECTION_IMPL *conn = S2C(session);

    struct {
        struct __wt_disagg_shared_metadata_qh *head;
        const char *prefix;
        uint32_t count;
    } queues[] = {
      {parked_creates, " parked", 0}, {&conn->disaggregated_storage.shared_metadata_qh, "", 0}};

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    WT_ERR(__wt_scr_alloc(session, 0, &buf));
    for (size_t i = 0; i < WT_ELEMENTS(queues); ++i) {
        if (queues[i].head == NULL)
            continue;
        uint32_t previous_count = count;
        WT_ERR(__disagg_metadata_ops_describe(
          session, buf, queues[i].head, table_name, queues[i].prefix, &count));
        queues[i].count = count - previous_count;
    }
    if (count > WT_DISAGG_QUEUE_LOG_MAX)
        WT_ERR(__wt_buf_catfmt(
          session, buf, "; %" PRIu32 " more not shown", count - WT_DISAGG_QUEUE_LOG_MAX));

    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_ERROR,
      "Queued shared metadata operations for table \"%s\" (%" PRIu32 " total, %" PRIu32
      " parked): %s",
      table_name, count, queues[0].count, count == 0 ? "none" : (const char *)buf->data);

err:
    __wt_scr_free(session, &buf);
}

/*
 * __disagg_shared_metadata_queue_log_state --
 *     Log the shared metadata queue length and the schema epochs.
 */
static void
__disagg_shared_metadata_queue_log_state(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn = S2C(session);
    WT_DISAGG_METADATA_OP *op;
    WT_TXN_GLOBAL *txn_global = &conn->txn_global;
    uint64_t creates = 0, removes = 0, unpublished = 0, updates = 0;
    char last_ckpt_string[WT_TS_INT_STRING_SIZE], stable_string[WT_TS_INT_STRING_SIZE],
      step_down_string[WT_TS_INT_STRING_SIZE];

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    for (op = __wt_disagg_shared_metadata_queue_first(session); op != NULL;
      op = __wt_disagg_shared_metadata_queue_next(op)) {
        switch (op->metadata_op) {
        case WT_SHARED_METADATA_NONE:
            break;
        case WT_SHARED_METADATA_UPDATE:
            ++updates;
            break;
        case WT_SHARED_METADATA_CREATE:
            ++creates;
            break;
        case WT_SHARED_METADATA_REMOVE:
            ++removes;
            break;
        }

        if (op->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED &&
          op->metadata_op != WT_SHARED_METADATA_UPDATE)
            ++unpublished;
    }

    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_ERROR,
      "Shared metadata queue (excl. parked): creates=%" PRIu64 ", removes=%" PRIu64
      ", unpublished=%" PRIu64 ", updates=%" PRIu64
      "; stable schema epoch=%s, last checkpoint schema epoch=%s, step-down schema epoch=%s, "
      "%s",
      creates, removes, unpublished, updates,
      __disagg_schema_epoch_to_string(
        __wt_get_stable_disaggregated_schema_epoch(session), stable_string, sizeof(stable_string)),
      __disagg_schema_epoch_to_string(
        __wt_atomic_load_uint64_relaxed(&txn_global->last_ckpt_disaggregated_schema_epoch),
        last_ckpt_string, sizeof(last_ckpt_string)),
      __disagg_schema_epoch_to_string(
        __wt_atomic_load_uint64_relaxed(&txn_global->step_down_disaggregated_schema_epoch),
        step_down_string, sizeof(step_down_string)),
      __wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader) ? "leader" : "follower");
}

/*
 * __disagg_check_epoch_deferral --
 *     Check that leaving an entry queued for a later checkpoint is legal, and count it.
 */
static int
__disagg_check_epoch_deferral(WT_SESSION_IMPL *session, WT_DISAGG_METADATA_OP *entry,
  wt_timestamp_t cur_schema_epoch, struct __wt_disagg_shared_metadata_qh *skipped_creates)
{
    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    if (__disagg_remove_is_checkpoint_violation(session, entry, cur_schema_epoch)) {
        __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_ERROR,
          "API violation: table \"%s\" was dropped at schema epoch %" PRIu64
          " and recreated, above the checkpoint's schema epoch %" PRIu64
          ": the checkpoint refers to the dropped generation",
          entry->table_name, entry->schema_epoch, cur_schema_epoch);
        __disagg_shared_metadata_queue_log_table(session, entry->table_name, skipped_creates);
        __disagg_shared_metadata_queue_log_state(session);
        WT_RET_PANIC(session, EINVAL,
          "API violation: checkpoint schema epoch refers to a dropped and recreated table");
    }

    __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
      "Defer metadata operation %s for table \"%s\" with schema epoch %" PRIu64,
      __wti_disagg_shared_metadata_op_to_string(entry->metadata_op), entry->table_name,
      entry->schema_epoch);
    WT_STAT_CONN_INCR(session, checkpoint_disagg_metadata_unstable);

    return (0);
}

/*
 * __disagg_parked_creates_panic --
 *     Panic on the creates this checkpoint parked, naming the DROP that blocks each one.
 *
 * The checkpoint's epoch is at or above the create's and below the drop's, so this checkpoint must
 *     include the table in shared metadata. But the table was dropped and its stable constituent
 *     was never created, so we have no data to write. Drop the table only once a checkpoint covers
 *     its create, to avoid this window.
 */
static int
__disagg_parked_creates_panic(WT_SESSION_IMPL *session,
  struct __wt_disagg_shared_metadata_qh *skipped_creates, wt_timestamp_t cur_schema_epoch)
{
    WT_DISAGG_METADATA_OP *skipped;
    wt_timestamp_t drop_epoch;
    char drop_desc[64];

    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    TAILQ_FOREACH (skipped, skipped_creates, q) {
        drop_epoch = __disagg_parked_create_drop_epoch(session, skipped);
        if (drop_epoch == WT_SCHEMA_EPOCH_NONE)
            WT_IGNORE_RET(__wt_snprintf(drop_desc, sizeof(drop_desc), "no DROP is queued for it"));
        else if (drop_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED)
            WT_IGNORE_RET(
              __wt_snprintf(drop_desc, sizeof(drop_desc), "its DROP was never published"));
        else
            WT_IGNORE_RET(__wt_snprintf(
              drop_desc, sizeof(drop_desc), "its DROP is at epoch %" PRIu64, drop_epoch));
        __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_ERROR,
          "API violation: Table \"%s\" was published with CREATE at epoch %" PRIu64
          " and %s. This checkpoint must include the table in shared metadata, but the table was "
          "dropped and we have no data to write.",
          skipped->table_name, skipped->schema_epoch, drop_desc);
        __disagg_shared_metadata_queue_log_table(session, skipped->table_name, skipped_creates);
    }
    __disagg_shared_metadata_queue_log_state(session);

    WT_RET_PANIC(session, EINVAL,
      "API violation: See above for details. Current schema epoch: %" PRIu64 ".", cur_schema_epoch);
}

/*
 * __disagg_requeue_skipped_creates --
 *     Return parked create entries to the head of the shared metadata queue, restoring their
 *     original order, so a later checkpoint revisits them.
 */
static void
__disagg_requeue_skipped_creates(
  WT_SESSION_IMPL *session, struct __wt_disagg_shared_metadata_qh *skipped_creates)
{
    WT_DISAGG_METADATA_OP *skipped;

    WT_ASSERT_SPINLOCK_OWNED(
      session, &S2C(session)->disaggregated_storage.shared_metadata_queue_lock);

    while (!TAILQ_EMPTY(skipped_creates)) {
        skipped = TAILQ_LAST(skipped_creates, __wt_disagg_shared_metadata_qh);
        TAILQ_REMOVE(skipped_creates, skipped, q);
        __disagg_shared_metadata_queue_insert_head(session, skipped);
    }
}

/*
 * __wt_disagg_shared_metadata_queue_process --
 *     Drain the shared metadata queue into the shared metadata table: apply every entry the
 *     checkpoint's schema epoch covers, leave the rest queued for a later checkpoint, and resolve
 *     the creates parked along the way. Returns the total checkpoint size of the shared rows the
 *     REMOVE entries deleted, so the caller can reduce the database size accordingly.
 */
int
__wt_disagg_shared_metadata_queue_process(
  WT_SESSION_IMPL *session, wt_timestamp_t cur_schema_epoch, uint64_t *drop_sizep)
{
    struct __wt_disagg_shared_metadata_qh skipped_creates;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_DISAGG_METADATA_OP *entry, *tmp;
    uint64_t entry_drop_size, time_start;

    WT_ASSERT(session, drop_sizep != NULL);
    conn = S2C(session);
    TAILQ_INIT(&skipped_creates);
    time_start = __wt_clock(session);

    /*
     * This requires schema lock to ensure that we capture a consistent snapshot of metadata entries
     * related to the given shared table, e.g., the various file, colgroup, table, and layered
     * entries.
     */
    WT_ASSERT_SPINLOCK_OWNED(session, &conn->schema_lock);

    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL; entry = tmp) {
        tmp = __wt_disagg_shared_metadata_queue_next(entry);

        /* Defer entries that belong to the next checkpoint. */
        if (entry->deferred) {
            __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
              "Defer metadata operation %s for table \"%s\"",
              __wti_disagg_shared_metadata_op_to_string(entry->metadata_op), entry->table_name);
            entry->deferred = false;
            continue;
        }

        /* Defer entries based on the schema epoch. */
        if (cur_schema_epoch != WT_SCHEMA_EPOCH_NONE && entry->schema_epoch > cur_schema_epoch) {
            WT_ERR(
              __disagg_check_epoch_deferral(session, entry, cur_schema_epoch, &skipped_creates));
            continue;
        }

        /* Park CREATE entries with no stable_value; cancel them if a matching REMOVE follows. */
        if (__disagg_handle_create_remove_pairing(session, entry, &skipped_creates))
            continue;

        /* Failpoint: inject error to test panic handling during queue processing. */
        if (FLD_ISSET(conn->timing_stress_flags,
              WT_TIMING_STRESS_FAILPOINT_DISAGG_CHECKPOINT_QUEUE_DRAIN)) {
            ret = __wt_set_return(session, WT_ERROR);
            goto err;
        }

        WT_STAT_CONN_INCR(session, checkpoint_disagg_metadata_apply);
        WT_ERR(__disagg_shared_metadata_op(session, entry, &entry_drop_size));
        *drop_sizep += entry_drop_size;

        __disagg_shared_metadata_queue_remove(session, entry);
        __disagg_shared_metadata_queue_free(session, &entry);
    }

    /*
     * A parked CREATE left while a step-down timestamp is set belongs to the era the pending
     * step-down begins, so put it back for a later leader era to complete. A violation parked
     * meanwhile is caught by the next era's drain. The schema lock held here serializes the
     * timestamp, making the relaxed load safe. Anything else is an API violation.
     */
    if (!TAILQ_EMPTY(&skipped_creates)) {
        if (__wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_timestamp) != WT_TS_NONE)
            __disagg_requeue_skipped_creates(session, &skipped_creates);
        else
            WT_ERR(__disagg_parked_creates_panic(session, &skipped_creates, cur_schema_epoch));
    }

err:
    /*
     * If we failed, put back the skipped creates, so that we can revisit them if the caller
     * attempts to create a checkpoint again.
     */
    if (ret != 0)
        __disagg_requeue_skipped_creates(session, &skipped_creates);
    /* By this point, the local list should no longer own any skipped creates. */
    WT_ASSERT(session, TAILQ_EMPTY(&skipped_creates));

    __disagg_schema_ops_stats_recount(session);
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    WT_STAT_CONN_SET(session, checkpoint_disagg_metadata_drain_time,
      WT_CLOCKDIFF_MS(__wt_clock(session), time_start));
    return (ret);
}

/*
 * __disagg_publish_check_step_down --
 *     Check a publish epoch against the step-down boundary: a table whose latest operation was
 *     issued before the boundary must be published at or below it, so the step-down checkpoint
 *     carries it, while one whose latest operation was issued inside the window belongs to the next
 *     era and can only be published above it. The caller holds the schema and queue locks.
 */
static int
__disagg_publish_check_step_down(
  WT_SESSION_IMPL *session, const char *table_name, wt_timestamp_t schema_epoch)
{
    WT_DISAGG_METADATA_OP *latest;
    wt_timestamp_t step_down_epoch;
    bool in_step_down_window;

    /* The schema lock held by the caller serializes the boundary, making the relaxed load safe. */
    step_down_epoch = __wt_atomic_load_uint64_relaxed(
      &S2C(session)->txn_global.step_down_disaggregated_schema_epoch);
    if (step_down_epoch == WT_SCHEMA_EPOCH_NONE)
        return (0);

    latest = __wt_disagg_table_latest_create_remove(session, table_name);
    in_step_down_window = latest != NULL && latest->in_step_down_window;

    if (in_step_down_window && schema_epoch <= step_down_epoch)
        WT_RET_MSG(session, EINVAL,
          "Cannot publish for table \"%s\" at schema epoch %" PRIu64
          " at or below the step down boundary %" PRIu64,
          table_name, schema_epoch, step_down_epoch);
    if (!in_step_down_window && schema_epoch > step_down_epoch)
        WT_RET_MSG(session, EINVAL,
          "Cannot publish for table \"%s\" at schema epoch %" PRIu64
          " above the step down boundary %" PRIu64
          ": the table's latest schema operation predates the boundary, so the step down "
          "checkpoint has to carry it",
          table_name, schema_epoch, step_down_epoch);

    return (0);
}

/*
 * __wt_disagg_btree_publish_if_covered --
 *     Publish the btree if the given schema epoch covers the epoch its create was published at.
 *     Reports through publishedp, which may be NULL, whether this call published the btree. The
 *     caller holds the schema lock.
 */
void
__wt_disagg_btree_publish_if_covered(
  WT_SESSION_IMPL *session, WT_BTREE *btree, wt_timestamp_t schema_epoch, bool *publishedp)
{
    wt_timestamp_t create_epoch;

    WT_ASSERT_SPINLOCK_OWNED(session, &S2C(session)->schema_lock);

    if (publishedp != NULL)
        *publishedp = false;

    /*
     * Re-check the awaiting-publication state: the eviction walk contends with the checkpoint, and
     * the btree may already be published.
     */
    if (!F_ISSET_ATOMIC_32(btree, WT_BTREE_AWAITS_PUBLISH))
        return;

    create_epoch = __wt_atomic_load_uint64_relaxed(&btree->create_schema_epoch);
    if (create_epoch == WT_SCHEMA_EPOCH_NONE || create_epoch > schema_epoch)
        return;

    F_CLR_ATOMIC_32(btree, WT_BTREE_AWAITS_PUBLISH);
    __wt_evict_file_exclusive_off(session);

    if (publishedp != NULL)
        *publishedp = true;
}

/*
 * __wt_disagg_btree_publish_for_eviction --
 *     Publish the current btree so eviction can write it out rather than hold it in memory until
 *     the next checkpoint. The caller holds the schema lock.
 */
void
__wt_disagg_btree_publish_for_eviction(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    bool published;

    btree = S2BT(session);
    conn = S2C(session);

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->schema_lock);

    /* Only the leader publishes, and only outside a role transition. */
    if (!__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader) ||
      F_ISSET_ATOMIC_32(conn, WT_CONN_RECONFIGURING_STEP_UP) ||
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_timestamp) != WT_TS_NONE)
        return;

    __wt_disagg_btree_publish_if_covered(
      session, btree, __wt_get_stable_disaggregated_schema_epoch(session), &published);
    if (published)
        WT_STAT_CONN_INCR(session, eviction_disagg_publish_cleared);
}

/*
 * __wt_disagg_shared_metadata_queue_publish --
 *     Publish schema operations in the shared metadata queue for the given object.
 */
int
__wt_disagg_shared_metadata_queue_publish(
  WT_SESSION_IMPL *session, const char *table_name, wt_timestamp_t schema_epoch)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_DISAGGREGATED_STORAGE *disagg;
    WT_DISAGG_METADATA_OP *entry;
    WT_DISAGG_SCHEMA_OPS_STATS schema_stats = WT_DISAGG_SCHEMA_OPS_STATS_INIT;
    wt_timestamp_t last_ckpt_epoch, prev_schema_epoch;
    bool found;

    conn = S2C(session);
    disagg = &conn->disaggregated_storage;
    prev_schema_epoch = WT_SCHEMA_EPOCH_NONE;
    found = false;

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->schema_lock);

    /*
     * Checkpoint pickup records its epoch and prunes the queue under the schema lock, so this sees
     * either both or neither.
     */
    last_ckpt_epoch =
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.last_ckpt_disaggregated_schema_epoch);

    __wt_spin_lock(session, &disagg->shared_metadata_queue_lock);

    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL;
      entry = __wt_disagg_shared_metadata_queue_next(entry)) {
        if (strcmp(entry->table_name, table_name) != 0) {
            __disagg_schema_ops_stats_add(&schema_stats, entry);
            continue;
        }
        found = true;

        /* Update unpublished schema epochs before any ordering or range checks. */
        if (entry->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED) {
            if (entry->metadata_op == WT_SHARED_METADATA_CREATE && entry->before_stable_epoch) {
                __disagg_shared_metadata_queue_log_table(session, table_name, NULL);
                __disagg_shared_metadata_queue_log_state(session);
                WT_ERR_PANIC(session, EINVAL,
                  "Publish requires table \"%s\" to be created after the stable disaggregated "
                  "schema epoch is set",
                  table_name);
            }
            WT_ERR(__disagg_publish_check_step_down(session, table_name, schema_epoch));
            /* The last checkpoint claims to cover every operation at or below its epoch. */
            if (schema_epoch <= last_ckpt_epoch)
                WT_ERR_MSG(session, EINVAL,
                  "Cannot publish for table \"%s\" at schema epoch %" PRIu64
                  " at or below the last checkpoint schema epoch %" PRIu64,
                  table_name, schema_epoch, last_ckpt_epoch);
            __wt_verbose_level_multi(session, WT_VERB_SCHEMA_EPOCH_DISAGG, WT_VERBOSE_DEBUG_2,
              "Publishing metadata operation %s for table \"%s\" to schema epoch %" PRIu64,
              __wti_disagg_shared_metadata_op_to_string(entry->metadata_op), entry->table_name,
              schema_epoch);
            entry->schema_epoch = schema_epoch;
            entry->published_time = __wt_clock(session);

            if (entry->metadata_op == WT_SHARED_METADATA_CREATE)
                __disagg_btree_stamp_create_epoch(session, entry->stable_uri, schema_epoch);
        }

        /* Check the ordering of schema epochs within the same table. */
        if (entry->schema_epoch < prev_schema_epoch)
            WT_ERR_MSG(session, EINVAL,
              "Schema epoch of metadata operation for table \"%s\" is out of order: current schema "
              "epoch %" PRIu64 ", previous schema epoch %" PRIu64,
              table_name, entry->schema_epoch, prev_schema_epoch);
        prev_schema_epoch = entry->schema_epoch;

        /* Check for already-published entries at a future schema epoch. */
        if (entry->schema_epoch > schema_epoch) {
            __disagg_shared_metadata_queue_log_table(session, table_name, NULL);
            __disagg_shared_metadata_queue_log_state(session);
            WT_ERR_PANIC(session, EINVAL,
              "Table \"%s\" has published schema operations at future schema epoch %" PRIu64
              ", while publishing at schema epoch %" PRIu64,
              table_name, entry->schema_epoch, schema_epoch);
        }
        __disagg_schema_ops_stats_add(&schema_stats, entry);
    }

    if (!found)
        WT_ERR_MSG(
          session, EINVAL, "No pending schema operations to publish for table \"%s\"", table_name);
    __disagg_schema_ops_stats_store(session, &schema_stats);

err:
    /* A failure can stop the walk after it stamped entries, so recount them. */
    if (ret != 0)
        __disagg_schema_ops_stats_recount(session);
    __wt_spin_unlock(session, &disagg->shared_metadata_queue_lock);
    return (ret);
}

/*
 * __disagg_metadata_table_init --
 *     Initialize the shared metadata table.
 */
static int
__disagg_metadata_table_init(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_SESSION_IMPL *internal_session;

    conn = S2C(session);

    WT_ERR(__wt_open_internal_session(conn, "disagg-init", false, 0, 0, &internal_session));
    WT_ERR(__wt_session_create(internal_session, WT_DISAGG_METADATA_URI,
      "block_manager=disagg,key_format=S,value_format=S,log=(enabled=false)"));

    /*
     * A follower should never access the live shared metadata dhandle. However, session->create
     * implicitly opens the live dhandle. To preserve this rule, we immediately expire the shared
     * metadata dhandle.
     *
     * FIXME-WT-17040: Investigate if it's necessary to create the shared metadata table on
     * followers.
     */
    if (!__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader)) {
        WT_WITHOUT_DHANDLE(
          session, ret = __wti_conn_dhandle_outdated(session, WT_DISAGG_METADATA_URI));
        WT_ERR_MSG_CHK(
          session, ret, "Marking data handle outdated failed: \"%s\"", WT_DISAGG_METADATA_URI);
    }
err:
    if (internal_session != NULL)
        WT_TRET(__wt_session_close_internal(internal_session));
    return (ret);
}

/*
 * __wti_disagg_set_last_materialized_lsn --
 *     Set the latest materialized LSN.
 */
int
__wti_disagg_set_last_materialized_lsn(WT_SESSION_IMPL *session, uint64_t lsn)
{
    WT_DISAGGREGATED_STORAGE *disagg;
    uint64_t cur_lsn;

    disagg = &S2C(session)->disaggregated_storage;
    cur_lsn = __wt_atomic_load_uint64_acquire(&disagg->last_materialized_lsn);

    if (cur_lsn > lsn)
        return (EINVAL); /* Can't go backwards. */

    __wt_atomic_store_uint64_release(&disagg->last_materialized_lsn, lsn);
    return (0);
}

/*
 * __disagg_config_get_checkpoint_lsn --
 *     Get the LSN of the checkpoint installed with checkpoint metadata; 0 if unknown.
 */
static int
__disagg_config_get_checkpoint_lsn(WT_SESSION_IMPL *session, const char **cfg, uint64_t *lsnp)
{
    WT_CONFIG_ITEM cval;

    *lsnp = WT_DISAGG_LSN_NONE;
    WT_CLEAR(cval);

    /* FIXME-WT-19115: The absence of LSN config can be not allowed. */
    WT_RET_NOTFOUND_OK(__wt_config_gets(session, cfg, "disaggregated.checkpoint_lsn", &cval));

    /*
     * A key with no value (len = 0) decodes as boolean true (1), so the length check avoids it.
     */
    if (cval.len > 0 && cval.val > 0)
        *lsnp = (uint64_t)cval.val;
    return (0);
}

/*
 * __disagg_abandon_checkpoint --
 *     Abandon the current incomplete checkpoint.
 *
 * If there are any updates after the last completed checkpoint beyond this point, performing any
 *     writes to the disaggregated tables may lead to undefined behavior, such as illegal delta
 *     chains with wrong backlink LSNs, committing updates from incomplete checkpoints, or even data
 *     loss in the case of not cleaning up abandoned page discards.
 */
static int
__disagg_abandon_checkpoint(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_DISAGGREGATED_STORAGE *disagg;
    WT_PAGE_LOG_ABANDON_CHECKPOINT_ARGS abandon_args;
    bool skipped;

    conn = S2C(session);
    disagg = &conn->disaggregated_storage;
    WT_CLEAR(abandon_args);

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->checkpoint_lock);

    /* Only the leader can abandon a checkpoint. */
    if (disagg->npage_log == NULL ||
      !__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader))
        WT_RET(EINVAL);

    /*
     * Call the PALI function to abandon the checkpoint. If there are no more updates after the last
     * complete checkpoint, the function would have no effect.
     */
    skipped = false;
    if (disagg->npage_log->page_log->pl_abandon_checkpoint_ext != NULL) {
        WT_ASSERT_ALWAYS(session, disagg->npage_log->page_log->pl_abandon_checkpoint == NULL,
          "Both pl_abandon_checkpoint and pl_abandon_checkpoint_ext cannot be non-NULL at the same "
          "time");
        /* A connection with no installed or written checkpoint has nothing to abandon. */
        uint64_t last_checkpoint_meta_lsn =
          __wt_atomic_load_uint64_acquire(&disagg->last_checkpoint_meta_lsn);
        if (disagg->last_checkpoint_lsn == WT_DISAGG_LSN_NONE) {
            WT_ASSERT_ALWAYS(session, last_checkpoint_meta_lsn == WT_DISAGG_LSN_NONE,
              "The last checkpoint LSN must be known before abandoning a checkpoint");
            skipped = true;
        } else {
            WT_ASSERT_ALWAYS(session, disagg->last_checkpoint_lsn > last_checkpoint_meta_lsn,
              "Meta lsn %" PRIx64 " must be less than complete lsn %" PRIx64 " for same checkpoint",
              last_checkpoint_meta_lsn, disagg->last_checkpoint_lsn);
            abandon_args.last_checkpoint_lsn = disagg->last_checkpoint_lsn;
            ret = disagg->npage_log->page_log->pl_abandon_checkpoint_ext(
              disagg->npage_log->page_log, &session->iface, &abandon_args);
        }
    } else
        ret = disagg->npage_log->page_log->pl_abandon_checkpoint(
          disagg->npage_log->page_log, &session->iface);

    if (!skipped) {
        if (ret == 0)
            WT_STAT_CONN_INCR(session, disagg_abandon_checkpoint_succeed);
        else
            WT_STAT_CONN_INCR(session, disagg_abandon_checkpoint_failed);
    }

    return (ret);
}

/*
 * __disagg_begin_checkpoint --
 *     Begin the next checkpoint.
 */
static int
__disagg_begin_checkpoint(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DISAGGREGATED_STORAGE *disagg;

    conn = S2C(session);
    disagg = &conn->disaggregated_storage;

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->checkpoint_lock);

    /* Only the leader can begin a global checkpoint. */
    if (disagg->npage_log == NULL ||
      !__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader))
        return (0);

    /* On fresh startup, load an empty key to key provider. */
    if (conn->key_provider != NULL) {
        WT_DISAGG_METADATA metadata = {0};
        WT_RET(__wti_disagg_load_crypt_key(session, &metadata));
    }

    __wt_verbose_debug2(session, WT_VERB_DISAGGREGATED_STORAGE,
      "Begin next disaggregated storage checkpoint: num_meta_put=%" PRIu64, disagg->num_meta_put);

    /* Store is sufficient because updates are protected by the checkpoint lock. */
    disagg->num_meta_put_at_ckpt_begin = disagg->num_meta_put;
    return (0);
}

/*
 * __disagg_wait_for_deferred_pickup --
 *     Adopt any checkpoint whose pickup was deferred before stepping up: the new leader must
 *     continue from the newest adopted checkpoint, or its own first checkpoint would fork the
 *     shared checkpoint lineage from an older ancestor. Retry while in-flight work blocks the
 *     adoption, the one condition that clears on its own; anything else is fatal, since a node that
 *     cannot adopt the newest checkpoint cannot lead from it.
 */
static int
__disagg_wait_for_deferred_pickup(WT_SESSION_IMPL *session)
{
    WT_DECL_RET;
    uint64_t retries, time_start, time_stop;

    time_start = __wt_clock(session);
    for (retries = 0;; ++retries) {
        ret = __wti_disagg_deferred_pickup_retry(session, true);
        if (ret != EBUSY)
            break;

        /* The adoption is expected to be blocked briefly; report only a protracted wait. */
        if (retries != 0 && retries % 100 == 0)
            __wt_verbose_warning(session, WT_VERB_DISAGGREGATED_STORAGE,
              "The deferred checkpoint adoption before step-up is blocked, retrying (%" PRIu64
              " retries)",
              retries);

        __wt_sleep(0, WT_DISAGG_RETRY_SLEEP_USECS);
    }
    time_stop = __wt_clock(session);

    WT_STAT_CONN_SET(session, disagg_step_up_deferred_pickup_retries, retries);
    WT_STAT_CONN_SET(
      session, disagg_step_up_deferred_pickup_retry_time, WT_CLOCKDIFF_MS(time_stop, time_start));
    __wt_verbose_debug1(session, WT_VERB_DISAGGREGATED_STORAGE,
      "Step up adopted the deferred checkpoint after %" PRIu64 " retries and %" PRIu64
      " milliseconds",
      retries, WT_CLOCKDIFF_MS(time_stop, time_start));

    return (ret);
}

/*
 * __disagg_restart_checkpoint --
 *     Restart the current checkpoint: Abandon the current checkpoint if it is incomplete, and begin
 *     a new checkpoint.
 */
static int
__disagg_restart_checkpoint(WT_SESSION_IMPL *session)
{
    WT_DECL_RET;
    uint64_t time_start, time_stop;

    WT_ASSERT_SPINLOCK_OWNED(session, &S2C(session)->checkpoint_lock);

    time_start = __wt_clock(session);
    WT_ERR_MSG_CHK(
      session, __disagg_abandon_checkpoint(session), "Failed to abandon the incomplete checkpoint");
    WT_ERR_MSG_CHK(session, __disagg_begin_checkpoint(session), "Failed to begin a new checkpoint");
    time_stop = __wt_clock(session);

    WT_STAT_CONN_SET(
      session, disagg_step_up_checkpoint_restart_time, WT_CLOCKDIFF_MS(time_stop, time_start));
    __wt_verbose_debug1(session, WT_VERB_DISAGGREGATED_STORAGE,
      "Step up restarted the checkpoint in %" PRIu64 " milliseconds",
      WT_CLOCKDIFF_MS(time_stop, time_start));

err:
    return (ret);
}

/*
 * __layered_assert_step_down_created --
 *     Assert a table created inside the step-down window has no stable constituent in the local
 *     metadata. A table missing from the check would send every cursor to an open that cannot
 *     succeed, and one wrongly included would hide the constituent it has.
 */
static int
__layered_assert_step_down_created(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_CURSOR *metadata_cursor;
    WT_DISAGG_METADATA_OP *entry;
    wt_timestamp_t step_down_epoch;
    bool legacy;

    conn = S2C(session);

    /*
     * In legacy mode the step-down checkpoint consumed every create that built a constituent, so
     * every queued create must be a window create. With schema epochs, uncovered creates
     * legitimately remain queued, so only window creates are checked.
     */
    legacy = __wt_get_stable_disaggregated_schema_epoch(session) == WT_SCHEMA_EPOCH_NONE;
    step_down_epoch =
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_disaggregated_schema_epoch);

    WT_RET(__wt_metadata_cursor(session, &metadata_cursor));

    __wt_spin_lock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);
    for (entry = __wt_disagg_shared_metadata_queue_first(session); entry != NULL;
      entry = __wt_disagg_shared_metadata_queue_next(entry)) {
        if (entry->metadata_op != WT_SHARED_METADATA_CREATE)
            continue;

        if (legacy)
            WT_ASSERT_ALWAYS(session, entry->stable_value == NULL,
              "create for \"%s\" with a stable constituent still queued at step-down",
              entry->stable_uri);

        /*
         * A create missing its stable table at or below the boundary claims coverage by a
         * checkpoint that had nothing to write for it.
         */
        if (step_down_epoch != WT_SCHEMA_EPOCH_NONE && entry->stable_value == NULL)
            WT_ASSERT_ALWAYS(session,
              entry->schema_epoch == WT_SCHEMA_EPOCH_UNPUBLISHED ||
                entry->schema_epoch > step_down_epoch,
              "create for \"%s\" with no stable constituent published at epoch %" PRIu64
              " at or below the step down boundary %" PRIu64,
              entry->stable_uri, entry->schema_epoch, step_down_epoch);

        /*
         * A window create is the table's newest create, unpublished and missing its stable table.
         * Older creates belong to dropped tables of the same name.
         */
        if (entry->schema_epoch != WT_SCHEMA_EPOCH_UNPUBLISHED || entry->stable_value != NULL ||
          __wt_disagg_table_latest_create_remove(session, entry->table_name) != entry)
            continue;

        metadata_cursor->set_key(metadata_cursor, entry->stable_uri);
        WT_ASSERT_ALWAYS(session, metadata_cursor->search(metadata_cursor) == WT_NOTFOUND,
          "window create \"%s\" has a stable constituent in the local metadata", entry->stable_uri);
    }
    __wt_spin_unlock(session, &conn->disaggregated_storage.shared_metadata_queue_lock);

    return (__wt_metadata_cursor_release(session, &metadata_cursor));
}

/*
 * __disagg_step_up --
 *     Step up to the node to the leader mode.
 */
static int
__disagg_step_up(WT_SESSION_IMPL *session)
{
    struct timespec tsp;
    WT_DECL_RET;
    WT_SESSION_IMPL *internal_session = NULL;
    uint64_t now;

    WT_CONNECTION_IMPL *conn = S2C(session);
    F_SET_ATOMIC_32(conn, WT_CONN_RECONFIGURING_STEP_UP);
    WT_STAT_CONN_SET(session, disagg_step_up_in_progress, 1);

    /*
     * Some functionality in stepping up needs a session that can open data handles. The default
     * session used to call this function cannot do that.
     */
    WT_ERR(__wt_open_internal_session(conn, "disagg-step-up", false, 0, 0, &internal_session));

    /*
     * We need to hold the checkpoint lock while stepping up, because if we change the role
     * concurrently with a checkpoint, it would do only a part of the work required for the new
     * role, leaving the database in an inconsistent state.
     */
    WT_ASSERT_SPINLOCK_OWNED(session, &conn->checkpoint_lock);

    __wt_verbose_debug1(
      session, WT_VERB_DISAGGREGATED_STORAGE, "%s", "Stepping up to the leader mode");

    tsp.tv_sec = 1;
    tsp.tv_nsec = 0;
    __wt_timing_stress(session, WT_TIMING_STRESS_DISAGG_ROLE_TRANSITION, &tsp);

    /*
     * The step-down timestamp and epoch never survive into a step-up: completing the step-down is
     * the only way they clear, so finding either set here means the role state machine was
     * violated.
     */
    WT_ASSERT_ALWAYS(session,
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_timestamp) == WT_TS_NONE,
      "stepping up while the step-down timestamp is set");
    WT_ASSERT_ALWAYS(session,
      __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_disaggregated_schema_epoch) ==
        WT_SCHEMA_EPOCH_NONE,
      "stepping up while the step-down disaggregated schema epoch is set");

    /*
     * Step up to the leader mode. We need to do this first, because the rest of the operations
     * below depend on WiredTiger already being in the leader mode.
     *
     * End the role era before publishing the role, and publish it with a release store: a reader
     * that observes the new role must also observe the bumped generation, or a snapshot could
     * validate against the old era and keep binding stable content across the transition. The
     * paired acquire is in the role read the stable bind dispatches on.
     */
    __wt_gen_next(session, WT_GEN_DISAGG_ROLE, NULL);
    __wt_atomic_store_bool_release(&conn->layered_table_manager.leader, true);
    WT_STAT_CONN_SET(session, disagg_role_leader, 1);

    /* A leader never adopts checkpoints: discard a pending deferred pickup. */
    __wti_disagg_clear_deferred_checkpoint_all(session);
    __wt_atomic_store_uint64_release(
      &conn->disaggregated_storage.pending_checkpoint_meta_lsn, WT_DISAGG_LSN_NONE);

    /*
     * If the newest picked-up checkpoint predates the write generation high-water mark in the
     * checkpoint metadata (an upgrade), derive the base write generation by scanning the local
     * metadata. No data has been written this run and the trees reopen for the new role below, so
     * the scanned generations all belong to earlier runs.
     */
    if (conn->disaggregated_storage.base_write_gen_missing) {
        WT_ERR(__wt_meta_correct_base_write_gen(session));
        conn->disaggregated_storage.base_write_gen_missing = false;
    }

    /*
     * Lift the base write generation past every generation this node has persisted. Picking up a
     * checkpoint adopts the aggregate another leader recorded, but a checkpoint this node wrote
     * itself is never picked up, so without this its own previous-reign generations stay above the
     * base and their transaction ids -- meaningless after the role change -- would be read as
     * current. Trees reopened for the new role then recognize their checkpoints as cross-run and
     * reset. Safe under the checkpoint lock held here.
     */
    __wt_atomic_store_uint64_relaxed(&conn->base_write_gen,
      WT_MAX(__wt_atomic_load_uint64_relaxed(&conn->base_write_gen),
        __wt_atomic_load_uint64_relaxed(&conn->max_write_gen) + 1));
    __wt_atomic_store_uint64_relaxed(&conn->max_write_gen,
      WT_MAX(__wt_atomic_load_uint64_relaxed(&conn->max_write_gen),
        __wt_atomic_load_uint64_relaxed(&conn->base_write_gen)));

    /*
     * Abandon the current checkpoint if it is incomplete, and begin a new one. We need to do this
     * before draining the ingest tables, so that the updates to the stable tables will be correctly
     * included in the new checkpoint.
     */
    WT_ERR(__disagg_restart_checkpoint(session));

    /*
     * We might not need to hold a checkpoint lock below this point, but we will keep it just to be
     * safe. If this becomes a problem, we can revisit whether we really need to hold the lock for
     * the remaining operations.
     */

    /* Create any missing stable tables. */
    WT_ERR_MSG_CHK(session, __layered_create_missing_stable_tables(internal_session),
      "Failed to create missing stable tables");

    /* Drain the ingest tables before switching to leader. */
    WT_ERR_MSG_CHK(session, __wti_layered_drain_ingest_tables(internal_session),
      "Failed to drain ingest tables");

    /*
     * Mark the shared disk cache read-only: reads can still reuse cached images but puts are
     * blocked. Record the transition time so the sweep server can mark the cache dead once the
     * grace period elapses.
     */
    WT_ASSERT(session,
      __wt_atomic_load_uint8_relaxed(&conn->cache->shared_dsk_cache.state) == WT_DSK_CACHE_ACTIVE);
    __wt_seconds(session, &now);
    __wt_atomic_store_uint64_relaxed(&conn->cache->shared_dsk_cache.readonly_since, now);
    __wt_atomic_store_uint8_release(&conn->cache->shared_dsk_cache.state, WT_DSK_CACHE_READONLY);

err:
    if (internal_session != NULL)
        WT_TRET(__wt_session_close_internal(internal_session));
    WT_STAT_CONN_SET(session, disagg_step_up_in_progress, 0);
    F_CLR_ATOMIC_32(conn, WT_CONN_RECONFIGURING_STEP_UP);
    return (ret);
}

/*
 * __disagg_mark_btree_outdated --
 *     Drain eviction from an open disaggregated btree and mark its dhandle outdated. Eviction can
 *     then discard dirty pages without reconciliation.
 */
static int
__disagg_mark_btree_outdated(WT_SESSION_IMPL *session, WT_DATA_HANDLE *dhandle)
{
    WT_BTREE *btree;
    WT_DECL_RET;

    if (!WT_DHANDLE_BTREE(dhandle) || !F_ISSET(dhandle, WT_DHANDLE_OPEN))
        return (0);

    /* Read-only btrees, such as checkpoint views, are never written and need no marking. */
    btree = (WT_BTREE *)dhandle->handle;
    if (!F_ISSET(btree, WT_BTREE_DISAGGREGATED) || F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY) ||
      __wt_atomic_load_bool_relaxed(&dhandle->outdated))
        return (0);

    WT_WITH_BTREE(session, btree, ret = __wt_evict_file_exclusive_on(session));
    WT_RET(ret);

    /*
     * Mark the handle outdated so that if we step back up as leader in the future, we open a fresh
     * one rather than reusing this handle's resident pages. Carrying those pages into a new leader
     * era lets the drain dirty a page that still holds an unresolved on-disk prepared cell before
     * the drain resolves it, which reconciliation cannot represent (leaked prepared update).
     */
    __wt_atomic_store_bool_relaxed(&dhandle->outdated, true);

    WT_WITH_BTREE(session, btree, __wt_evict_file_exclusive_off(session));
    return (0);
}

/*
 * __disagg_mark_btrees_outdated_then_step_down --
 *     Mark all disaggregated btrees outdated, then step down to follower mode. The outdated mark
 *     makes the next leader open fresh handles instead of reusing them.
 */
static int
__disagg_mark_btrees_outdated_then_step_down(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DATA_HANDLE *dhandle;
    WT_DECL_RET;

    conn = S2C(session);

    for (dhandle = NULL;;) {
        WT_DHANDLE_NEXT(session, dhandle, &conn->dhqh, q);
        if (dhandle == NULL)
            break;

        /* Keep the history store available until eviction has drained from all other btrees. */
        if (WT_IS_HS(dhandle))
            continue;

        /*
         * Tables created during the step-down window get a stable constituent on step-up, so clear
         * the mark that makes cursors skip the stable open. Must stay ahead of the release store of
         * the follower role below: readers resolve the role first, so observing the follower role
         * guarantees they observe this store.
         */
        if (dhandle->type == WT_DHANDLE_TYPE_LAYERED) {
            __wt_atomic_store_bool_relaxed(
              &((WT_LAYERED_TABLE *)dhandle)->step_down_created, false);
            continue;
        }

        WT_RET(__disagg_mark_btree_outdated(session, dhandle));
    }

    /*
     * Find and process the shared history store last. The handle-list read lock protects the
     * dhandle's lifetime. The schema lock and HS sweep exclusion keep it open, so no explicit
     * dhandle reference or session-in-use pin is needed.
     */
    WT_ASSERT(session, session->dhandle == NULL);
    ret = __wt_conn_dhandle_find(session, WT_HS_URI_SHARED, NULL);
    if (ret == 0) {
        dhandle = session->dhandle;
        WT_DHANDLE_CLEAR(session);
        ret = __disagg_mark_btree_outdated(session, dhandle);
    }
    WT_RET_NOTFOUND_OK(ret);

    /*
     * Step down to the follower mode, ending the role era before publishing the role. The release
     * store pairs with the acquire in the role read a stable bind dispatches on, so a reader that
     * sees the follower role also sees the bumped generation.
     */
    __wt_gen_next(session, WT_GEN_DISAGG_ROLE, NULL);
    __wt_atomic_store_bool_release(&conn->layered_table_manager.leader, false);
    WT_STAT_CONN_SET(session, disagg_role_leader, 0);
    return (0);
}

/*
 * __disagg_assert_no_active_writes_callback --
 *     Check that application writers have finished or are waiting for prepared resolution.
 */
static int
__disagg_assert_no_active_writes_callback(
  WT_SESSION_IMPL *session, WT_SESSION_IMPL *txn_session, bool *exit_walkp, void *cookiep)
{
    WT_UNUSED(exit_walkp);
    WT_UNUSED(cookiep);

    WT_ASSERT_ALWAYS(session,
      txn_session->txn->mod_count == 0 ||
        (F_ISSET(txn_session->txn, WT_TXN_PREPARE) &&
          !F_ISSET(txn_session, WT_SESSION_RESOLVING_TXN)),
      "application write transaction is active during disaggregated step-down");
    return (0);
}

/*
 * WT_DISAGG_PREPARED_SESSIONS --
 *     The sessions holding a prepared transaction at step-down.
 */
typedef struct {
    WT_SESSION_IMPL **sessions;
    size_t alloc;
    u_int count;
} WT_DISAGG_PREPARED_SESSIONS;

/*
 * __disagg_step_down_prepared_session_callback --
 *     Record a session that holds a prepared write transaction.
 */
static int
__disagg_step_down_prepared_session_callback(
  WT_SESSION_IMPL *session, WT_SESSION_IMPL *txn_session, bool *exit_walkp, void *cookiep)
{
    WT_DISAGG_PREPARED_SESSIONS *prepared;
    WT_TXN *txn;

    WT_UNUSED(exit_walkp);
    prepared = (WT_DISAGG_PREPARED_SESSIONS *)cookiep;
    txn = txn_session->txn;

    if (!F_ISSET(txn, WT_TXN_PREPARE) || txn->mod_count == 0)
        return (0);

    WT_RET(__wt_realloc_def(session, &prepared->alloc, prepared->count + 1, &prepared->sessions));
    prepared->sessions[prepared->count++] = txn_session;
    return (0);
}

/*
 * __disagg_step_down_copy_prepared --
 *     Copy the updates of prepared transactions still open at step-down to ingest.
 */
static int
__disagg_step_down_copy_prepared(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_DISAGG_PREPARED_SESSIONS prepared;
    u_int i;

    conn = S2C(session);
    WT_CLEAR(prepared);

    /*
     * Session open and close allocate and free transactions, so find the prepared transactions
     * under the lock that serializes them. The copy itself opens cursors and cannot hold that lock;
     * the sessions found stay valid because their owners must not use them during the step-down.
     */
    WT_STAT_CONN_INCR(session, txn_walk_sessions);
    __wt_spin_lock(session, &conn->api_lock);
    ret = __wt_session_array_walk(
      session, __disagg_step_down_prepared_session_callback, true, &prepared);
    __wt_spin_unlock(session, &conn->api_lock);
    WT_ERR(ret);

    for (i = 0; i < prepared.count; i++)
        WT_ERR(__wt_txn_stepdown_copy_prepared(session, prepared.sessions[i]));

err:
    __wt_free(session, prepared.sessions);
    return (ret);
}

/*
 * __disagg_step_down_int --
 *     Step down to the follower mode. The session must hold the checkpoint and schema locks.
 */
static int
__disagg_step_down_int(WT_SESSION_IMPL *session)
{
    struct timespec tsp;
    WT_DECL_RET;
    WT_SHARED_DSK_CACHE *shared_dsk_cache;
    wt_timestamp_t ckpt_ts, stable_epoch, stable_ts, step_down_epoch, step_down_ts;
    char ts_string[2][WT_TS_INT_STRING_SIZE];

    WT_CONNECTION_IMPL *conn = S2C(session);
    WT_STAT_CONN_SET(session, disagg_step_down_in_progress, 1);
    WT_ASSERT_SPINLOCK_OWNED(session, &conn->checkpoint_lock);
    WT_ASSERT_SPINLOCK_OWNED(session, &conn->schema_lock);

    __wt_verbose_debug1(
      session, WT_VERB_DISAGGREGATED_STORAGE, "%s", "Stepping down to the follower mode");

    tsp.tv_sec = 1;
    tsp.tv_nsec = 0;
    __wt_timing_stress(session, WT_TIMING_STRESS_DISAGG_ROLE_TRANSITION, &tsp);

    /*
     * WT_TXN structures are allocated and freed as sessions are activated and closed. Lock the
     * session open/close to ensure we don't race.
     */
    WT_STAT_CONN_INCR(session, txn_walk_sessions);
    __wt_spin_lock(session, &conn->api_lock);
    ret = __wt_session_array_walk(session, __disagg_assert_no_active_writes_callback, true, NULL);
    __wt_spin_unlock(session, &conn->api_lock);
    WT_ERR(ret);

    /*
     * Copy prepared updates to ingest while this node is still the leader, so no follower reader
     * sees ingest without them.
     */
    WT_ERR(__disagg_step_down_copy_prepared(session));

    /*
     * Mark disaggregated btrees outdated before switching role to follower so eviction discards
     * their pages instead of writing them, and the split paths refuse to run on them.
     */
    WT_WITH_HANDLE_LIST_READ_LOCK(
      session, ret = __disagg_mark_btrees_outdated_then_step_down(session));
    WT_ERR(ret);

    /*
     * Re-enable the shared disk cache on step-down. Create the table only if this node never had
     * one, otherwise it was kept alive and is reused.
     */
    shared_dsk_cache = &conn->cache->shared_dsk_cache;
    if (shared_dsk_cache->hash == NULL)
        WT_IGNORE_RET(
          __wt_shared_dsk_cache_init(session, WT_SHARED_DSK_CACHE_DEFAULT_HASH_SIZE(session)));

    WT_ASSERT(session, shared_dsk_cache->hash != NULL);
    if (shared_dsk_cache->hash != NULL)
        __wt_atomic_store_uint8_release(&shared_dsk_cache->state, WT_DSK_CACHE_ACTIVE);

    /*
     * If a step-down timestamp was set, the step-down checkpoint must have landed exactly on it:
     * the application advances stable to the step-down timestamp so the checkpoint holds everything
     * up to that point and nothing newer. A mismatch means the checkpoint captured a different
     * boundary than the one writes were split on; advancing stable is the application's
     * responsibility, so treat a mismatch as a fatal protocol violation.
     */
    step_down_ts = __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_timestamp);
    if (step_down_ts != WT_TS_NONE) {
        stable_ts = __wt_get_stable_timestamp(session);
        WT_ASSERT_ALWAYS(session, stable_ts == step_down_ts,
          "stable timestamp %s does not match the step down timestamp %s at step down",
          __wt_timestamp_to_string(stable_ts, ts_string[0]),
          __wt_timestamp_to_string(step_down_ts, ts_string[1]));

        /*
         * The same holds in epoch space: the stable epoch must have been advanced to meet the
         * boundary so the step-down checkpoint covers every published operation of this era.
         */
        step_down_epoch =
          __wt_atomic_load_uint64_relaxed(&conn->txn_global.step_down_disaggregated_schema_epoch);
        if (step_down_epoch != WT_SCHEMA_EPOCH_NONE) {
            stable_epoch = __wt_get_stable_disaggregated_schema_epoch(session);
            WT_ASSERT_ALWAYS(session, stable_epoch == step_down_epoch,
              "stable disaggregated schema epoch %s does not match the step down disaggregated "
              "schema epoch %s at step down",
              __wt_timestamp_to_string(stable_epoch, ts_string[0]),
              __wt_timestamp_to_string(step_down_epoch, ts_string[1]));
        }

        /* Window creates only exist while the timestamp is set. */
        WT_ERR(__layered_assert_step_down_created(session));

        /*
         * Stable reaching the boundary is not enough: the checkpoint written at that boundary is
         * what the next leader picks up, so a checkpoint behind the step-down timestamp leaves the
         * writes in between only on this node.
         */
        ckpt_ts =
          __wt_atomic_load_uint64_acquire(&conn->disaggregated_storage.last_checkpoint_timestamp);
        WT_ASSERT_ALWAYS(session, ckpt_ts == step_down_ts,
          "last checkpoint timestamp %s does not match the step down timestamp %s at step down",
          __wt_timestamp_to_string(ckpt_ts, ts_string[0]),
          __wt_timestamp_to_string(step_down_ts, ts_string[1]));
    }

    /*
     * Clear the step-down timestamp. No write transaction runs concurrently with the step-down, but
     * the lock is still required for readers: transaction begin reads the step-down timestamp under
     * it, so a transaction that sees the timestamp cleared is guaranteed to also see the earlier
     * switch of the role to follower. Without that ordering a reader could observe the stale leader
     * role with no step-down timestamp and read only stable, missing ingest content.
     */
    __wt_writelock(session, &conn->txn_global.step_down_lock);
    __wt_atomic_store_uint64_relaxed(&conn->txn_global.step_down_timestamp, WT_TS_NONE);
    __wt_writeunlock(session, &conn->txn_global.step_down_lock);

    /* The schema lock held in this function orders the schema epoch assignment. */
    __wt_atomic_store_uint64_relaxed(
      &conn->txn_global.step_down_disaggregated_schema_epoch, WT_SCHEMA_EPOCH_NONE);

    if (step_down_ts != WT_TS_NONE)
        WT_STAT_CONN_INCR(session, disagg_step_down_completed);
    WT_STAT_CONN_SET(session, txn_stepdown_ts_set, 0);
    WT_STAT_CONN_SET(session, txn_stepdown_epoch_set, 0);

err:
    WT_STAT_CONN_SET(session, disagg_step_down_in_progress, 0);
    return (ret);
}

/*
 * __disagg_step_down --
 *     Step down to the follower mode on a dedicated internal session.
 */
static int
__disagg_step_down(WT_SESSION_IMPL *session)
{
    WT_DECL_RET;
    WT_SESSION_IMPL *internal_session;

    /*
     * The default session calling this function is shared between threads: it must not open data
     * handles, and because lock ownership is tracked in per-session flags, it must not hold locks
     * across the step-down either.
     */
    WT_RET(
      __wt_open_internal_session(S2C(session), "disagg-step-down", false, 0, 0, &internal_session));

    /*
     * The schema lock serializes two things against the step-down.
     *
     * First, application schema operations: the step-down changes layered-table state underneath
     * them. The shared metadata queue survives it, for a later leader era to drain.
     *
     * Second, cursor opens: every btree open runs under the schema lock, so holding it here means
     * an open either completes before the step-down, and the walk below sees the handle and marks
     * it read-only, or starts after the role change, and the open itself refuses to produce a live
     * stable tree on a follower. Without this ordering an open could straddle the step-down: read
     * the leader role before it, finish after the walk, and leave a writable live stable tree on a
     * follower that nothing ever marks.
     */
    WT_WITH_CHECKPOINT_LOCK(internal_session,
      WT_WITH_SCHEMA_LOCK(internal_session, ret = __disagg_step_down_int(internal_session)));
    WT_TRET(__wt_session_close_internal(internal_session));
    return (ret);
}

/*
 * __wt_disagg_config_get_role --
 *     Parse the disaggregated role from the configuration and return whether this node is a leader.
 */
int
__wt_disagg_config_get_role(WT_SESSION_IMPL *session, const char **cfg, bool *leaderp)
{
    WT_CONFIG_ITEM cval;

    WT_RET(__wt_config_gets(session, cfg, "disaggregated.role", &cval));
    if (cval.len == 0 || WT_CONFIG_LIT_MATCH("follower", cval))
        *leaderp = false;
    else if (WT_CONFIG_LIT_MATCH("leader", cval))
        *leaderp = true;
    else
        WT_RET_MSG(session, EINVAL, "Invalid node role");

    return (0);
}

/*
 * __wti_disagg_adopt_stable_tombstone_encoding --
 *     Adopt the stable-table tombstone encoding mode detected from the data: the compatible version
 *     of a picked-up checkpoint's metadata, or unescaped for a new database. A mode forced by
 *     configuration wins over detection, with a warning when the two disagree. The mode changing
 *     after adoption means the shared storage was rewritten in a different format, so panic rather
 *     than corrupt reads by switching mid-run.
 */
int
__wti_disagg_adopt_stable_tombstone_encoding(
  WT_SESSION_IMPL *session, bool encoding, const char *how)
{
    WT_DISAGGREGATED_STORAGE *disagg;
    bool current;

    disagg = &S2C(session)->disaggregated_storage;
    current = F_ISSET(disagg, WT_DISAGG_STABLE_TOMBSTONE_ENCODING);

    if (F_ISSET(disagg, WT_DISAGG_STABLE_TOMBSTONE_ENCODING_FORCED)) {
        if (encoding != current)
            __wt_verbose_warning(session, WT_VERB_DISAGGREGATED_STORAGE,
              "stable tombstone encoding is forced %s by configuration, overriding the %s mode "
              "indicated by %s",
              current ? "on" : "off", encoding ? "on" : "off", how);
        return (0);
    }

    /* Followers re-adopt on every pickup; the mode must never change between pickups. */
    if (disagg->stable_tombstone_encoding_adopted && encoding != current)
        return (__wt_panic(session, WT_PANIC,
          "stable tombstone encoding changed from %s to %s (%s); the shared storage was rewritten "
          "in a different format",
          current ? "on" : "off", encoding ? "on" : "off", how));

    if (encoding)
        F_SET(disagg, WT_DISAGG_STABLE_TOMBSTONE_ENCODING);
    else
        F_CLR(disagg, WT_DISAGG_STABLE_TOMBSTONE_ENCODING);
    disagg->stable_tombstone_encoding_adopted = true;
    WT_STAT_CONN_SET(session, disagg_stable_tombstone_encoding, encoding ? 1 : 2);
    __wt_verbose_info(session, WT_VERB_DISAGGREGATED_STORAGE, "stable tombstone encoding %s (%s)",
      encoding ? "on" : "off", how);
    return (0);
}

/*
 * __disagg_config_tombstone_encoding_break_glass --
 *     Apply the stable-table tombstone encoding override. By default the mode is automatic, adopted
 *     from the data at checkpoint pickup; an explicit setting forces it, overriding detection. The
 *     option is only accepted at wiredtiger_open, so the mode cannot change for the life of the
 *     connection; mixing escaped and unescaped values in one data set corrupts reads.
 *
 * FIXME-WT-18206: remove the override along with the legacy escaped-stable support.
 */
static int
__disagg_config_tombstone_encoding_break_glass(WT_SESSION_IMPL *session, const char **cfg)
{
    WT_CONFIG_ITEM cval;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    bool want_encoding;

    conn = S2C(session);

    WT_ERR_NOTFOUND_OK(
      __wt_config_gets(session, cfg, "disaggregated.legacy_tombstone_encoding_break_glass", &cval),
      true);
    if (ret == 0 && cval.len > 0) {
        want_encoding = WT_CONFIG_LIT_MATCH("true", cval);
        F_SET(&conn->disaggregated_storage, WT_DISAGG_STABLE_TOMBSTONE_ENCODING_FORCED);
        if (want_encoding)
            F_SET(&conn->disaggregated_storage, WT_DISAGG_STABLE_TOMBSTONE_ENCODING);
        else
            F_CLR(&conn->disaggregated_storage, WT_DISAGG_STABLE_TOMBSTONE_ENCODING);
        WT_STAT_CONN_SET(session, disagg_stable_tombstone_encoding, want_encoding ? 1 : 2);
        __wt_verbose_info(session, WT_VERB_DISAGGREGATED_STORAGE,
          "stable tombstone encoding %s (forced by configuration)", want_encoding ? "on" : "off");
    }

err:
    return (ret == WT_NOTFOUND ? 0 : ret);
}

/*
 * __disagg_config_stepdown_write_mirroring --
 *     Configure whether leader writes during the step-down window are mirrored.
 */
static int
__disagg_config_stepdown_write_mirroring(WT_SESSION_IMPL *session, const char **cfg)
{
    WT_CONFIG_ITEM cval;

    WT_RET_NOTFOUND_OK(
      __wt_config_gets(session, cfg, "disaggregated.stepdown_write_mirroring", &cval));

    if (cval.val != 0)
        F_SET(&S2C(session)->disaggregated_storage, WT_DISAGG_STEPDOWN_WRITE_MIRRORING);

    return (0);
}

/*
 * __wti_disagg_conn_config --
 *     Parse and setup the disaggregated server options for the connection.
 */
int
__wti_disagg_conn_config(WT_SESSION_IMPL *session, const char **cfg, bool reconfig)
{
    WT_CONFIG_ITEM cval;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_ITEM complete_checkpoint_meta;
    WT_NAMED_PAGE_LOG *npage_log;
    uint64_t last_checkpoint_lsn, time_start, time_stop;
    bool leader, picked_up, was_leader;

    conn = S2C(session);
    leader = was_leader = __wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader);
    npage_log = NULL;
    last_checkpoint_lsn = WT_DISAGG_LSN_NONE;
    picked_up = false;

    WT_CLEAR(complete_checkpoint_meta);

    /*
     * Parse strict_checkpoint_metadata first: a reconfigure call may contain both this setting and
     * a checkpoint_meta to pick up, and the pickup below must already run with the new setting. The
     * setting keeps its previous value unless the configuration string names it explicitly.
     */
    WT_ERR_NOTFOUND_OK(
      __wt_config_gets(session, cfg, "disaggregated.strict_checkpoint_metadata", &cval), true);
    if (ret == 0 && cval.len > 0) {
        if (WT_CONFIG_LIT_MATCH("true", cval))
            F_SET(&conn->disaggregated_storage, WT_DISAGG_STRICT_CHECKPOINT_METADATA);
        else
            F_CLR(&conn->disaggregated_storage, WT_DISAGG_STRICT_CHECKPOINT_METADATA);
    }

    /*
     * Parse the stable tombstone encoding override before any checkpoint pickup below, so a forced
     * mode is in place when pickup would otherwise adopt the checkpoint's mode. The option is not
     * part of the reconfigure schema.
     */
    if (!reconfig)
        WT_ERR(__disagg_config_tombstone_encoding_break_glass(session, cfg));

    if (!reconfig)
        WT_ERR(__disagg_config_stepdown_write_mirroring(session, cfg));

    /* Reconfigure-only settings. */
    if (reconfig) {
        WT_STAT_CONN_INCR(session, disagg_conn_reconfig);

        /* Pick up a new checkpoint (followers only). */
        WT_ERR_NOTFOUND_OK(
          __wt_config_gets(session, cfg, "disaggregated.checkpoint_meta", &cval), true);
        if (ret == 0 && cval.len > 0) {
            /*
             * FIXME-WT-14733: currently the leader silently ignores the checkpoint_meta
             * configuration as it may have an obsolete configuration in its base config when it is
             * still a follower.
             */
            if (!leader) {
                /*
                 * The LSN is applied with the checkpoint, in the same call and under the same lock:
                 * an install without one records the checkpoint as unknown, so a later abandon
                 * cannot name a boundary this node does not have.
                 */
                WT_ERR(__disagg_config_get_checkpoint_lsn(session, cfg, &last_checkpoint_lsn));
                WT_ERR_MSG_CHK(session,
                  __wti_disagg_pick_up_checkpoint_meta(
                    session, cval.str, cval.len, false, last_checkpoint_lsn),
                  "Failed to pick up a new checkpoint (LSN %" PRIu64 ") with config: %.*s",
                  last_checkpoint_lsn, (int)cval.len, cval.str);
            }
        }
    }

    /* Common settings between initial connection config and reconfig. */

    /* Get the last materialized LSN. */
    /* FIXME-WT-15447 Consider deprecating this. */
    WT_ERR_NOTFOUND_OK(
      __wt_config_gets(session, cfg, "disaggregated.last_materialized_lsn", &cval), true);
    if (ret == 0 && cval.len > 0 && cval.val >= 0)
        WT_ERR_MSG_CHK(session, __wti_disagg_set_last_materialized_lsn(session, (uint64_t)cval.val),
          "Failed to set the last materialized LSN to %" PRIu64, (uint64_t)cval.val);

    /* Get the configured role. */
    WT_ERR(__wt_disagg_config_get_role(session, cfg, &leader));

    if (!reconfig) {
        /* Set the initial role. */
        __wt_atomic_store_bool_relaxed(&conn->layered_table_manager.leader, leader);
        WT_STAT_CONN_SET(session, disagg_role_leader, leader ? 1 : 0);
    } else if (!was_leader && leader) {
        /*
         * Stop the deferred pickup server first: a leader has no use for it, and stopping it here
         * waits out at most one in-flight adoption, leaving the adoption below a single uncontended
         * actor instead of a competitor behind the checkpoint lock.
         */
        WT_ERR(__wti_disagg_deferred_pickup_server_destroy(session));

        /*
         * Start the role transition before the forced adoption below: bumping the generation here
         * refuses, at their next stable bind, the snapshots whose pins the forced adoption is about
         * to adopt over. Those snapshots span the role change and are refused regardless; refusing
         * them from here on is what lets binds resolve the checkpoint name without the checkpoint
         * lock. Snapshots established after this point pin the pending checkpoint, so the adoption
         * is consistent for them. Role transitions are serialized by reconfigure, so the increment
         * needs no lock; binds racing it are refused by re-checking the generation after they
         * resolve.
         */
        __wt_gen_next(session, WT_GEN_DISAGG_ROLE, NULL);

        WT_ERR_MSG_CHK(session, __disagg_wait_for_deferred_pickup(session),
          "failed to adopt a deferred checkpoint before step-up");

        /* Follower step-up. */
        time_start = __wt_clock(session);
        WT_WITH_CHECKPOINT_LOCK(session, ret = __disagg_step_up(session));
        time_stop = __wt_clock(session);
        WT_ERR_MSG_CHK(session, ret, "Failed to step up to the leader role");

        /* Checkpoint cleanup is leader-only work, start/restart cleanup thread. */
        WT_ERR(__wt_checkpoint_cleanup_start(session));

        WT_STAT_CONN_SET(session, disagg_step_up_time, WT_CLOCKDIFF_MS(time_stop, time_start));
        __wt_verbose_debug1(session, WT_VERB_DISAGGREGATED_STORAGE,
          "Step up completed in %" PRIu64 " milliseconds", WT_CLOCKDIFF_MS(time_stop, time_start));
    } else if (was_leader && !leader) {
        /* Checkpoint cleanup is leader-only work, thread stays down until the next step-up. */
        WT_ERR(__wt_checkpoint_cleanup_stop(session));

        /* Leader step-down. */
        time_start = __wt_clock(session);
        ret = __disagg_step_down(session);
        time_stop = __wt_clock(session);
        WT_ERR_MSG_CHK(session, ret, "Failed to step down to the follower role");

        /* A follower needs the deferred pickup server again. */
        WT_ERR(__wti_disagg_deferred_pickup_server_create(session));

        WT_STAT_CONN_SET(session, disagg_step_down_time, WT_CLOCKDIFF_MS(time_stop, time_start));
        __wt_verbose_debug1(session, WT_VERB_DISAGGREGATED_STORAGE,
          "Step down completed in %" PRIu64 " milliseconds",
          WT_CLOCKDIFF_MS(time_stop, time_start));
    }
    /* Connection init settings only. */

    if (reconfig)
        goto err;

    /* Remember the configuration. */
    WT_ERR(__wt_config_gets(session, cfg, "disaggregated.page_log", &cval));
    WT_ERR(__wt_strndup(session, cval.str, cval.len, &conn->disaggregated_storage.page_log));

    /* Setup any configured page log. */
    WT_ERR(__wt_config_gets(session, cfg, "disaggregated.page_log", &cval));
    WT_ERR(__wt_schema_open_page_log(session, &cval, &npage_log));
    conn->disaggregated_storage.npage_log = npage_log;

    if (npage_log != NULL) {
        /* Set up a handle for accessing shared metadata. */
        WT_ERR(npage_log->page_log->pl_open_handle(npage_log->page_log, &session->iface,
          WT_SPECIAL_PALI_TURTLE_FILE_ID, &conn->disaggregated_storage.page_log_meta));

        /* Set up a handle for accessing the key provider table if configured. */
        if (conn->key_provider != NULL)
            WT_ERR(npage_log->page_log->pl_open_handle(npage_log->page_log, &session->iface,
              WT_SPECIAL_PALI_KEY_PROVIDER_FILE_ID,
              &conn->disaggregated_storage.page_log_key_provider));
    }

    /* FIXME-WT-14965: Exit the function immediately if this check returns false. */
    if (__wt_conn_is_disagg(session)) {
        /*
         * FIXME-WT-17177: Read-only connections are currently not supported with disaggregated
         * storage.
         */
        if (F_ISSET(conn, WT_CONN_READONLY))
            WT_ERR_MSG(session, ENOTSUP,
              "disaggregated storage is not supported with read-only connections");

        WT_ERR(__wti_layered_table_manager_init(session));

        /* Static capability descriptors: what this binary writes and supports. */
        WT_STAT_CONN_SET(
          session, disagg_checkpoint_binary_version, WT_DISAGG_CHECKPOINT_META_VERSION);
        WT_STAT_CONN_SET(session, disagg_checkpoint_binary_compatible_version,
          WT_DISAGG_CHECKPOINT_META_VERSION_STABLE_UNENCODED);

        /* Initialize the shared metadata table. */
        WT_ERR(__disagg_metadata_table_init(session));

        /* Pick up the selected checkpoint. */
        WT_ERR_NOTFOUND_OK(
          __wt_config_gets(session, cfg, "disaggregated.checkpoint_meta", &cval), true);
        if (ret == 0 && cval.len > 0) {
            WT_ERR(__disagg_config_get_checkpoint_lsn(session, cfg, &last_checkpoint_lsn));
            WT_ERR_MSG_CHK(session,
              __wti_disagg_pick_up_checkpoint_meta(
                session, cval.str, cval.len, true, last_checkpoint_lsn),
              "Failed to pick up a new checkpoint with config: %.*s", (int)cval.len, cval.str);
            picked_up = true;
        }

        /* If we are starting as primary (e.g., for internal testing), pick up the newest one. */
        if (leader && !picked_up) {
            ret = __wti_layered_get_disagg_checkpoint(
              session, cfg, &last_checkpoint_lsn, NULL, &complete_checkpoint_meta);
            WT_ERR_NOTFOUND_OK(ret, true);
            if (ret == 0) {
                /* Pick up the checkpoint we just found. */
                ret = __wti_disagg_pick_up_checkpoint_meta(session, complete_checkpoint_meta.data,
                  complete_checkpoint_meta.size, true, last_checkpoint_lsn);
                WT_ERR_MSG_CHK(session, ret, "Failed to pick up checkpoint metadata");
            } else if (WT_CHECK_AND_RESET(ret, WT_NOTFOUND)) {
                __wt_verbose_debug2(session, WT_VERB_DISAGGREGATED_STORAGE, "%s",
                  "Did not find any complete checkpoint to pick up at startup");
                /* No checkpoint means a new database, which stores stable values unescaped. */
                if (!F_ISSET(
                      &conn->disaggregated_storage, WT_DISAGG_STABLE_TOMBSTONE_ENCODING_FORCED))
                    WT_ERR(__wti_disagg_adopt_stable_tombstone_encoding(
                      session, false, "a new database"));
            }
        }

        /*
         * If we are starting as a primary, abandon the incomplete checkpoint that follows the one
         * this node continues from. The pickup above recorded that checkpoint's completion LSN.
         */
        if (leader) {
            WT_WITH_CHECKPOINT_LOCK(session, ret = __disagg_abandon_checkpoint(session));
            WT_ERR_MSG_CHK(session, ret, "Failed to abandon the incomplete checkpoint");
        }

        /* If we are starting as primary (e.g., for internal testing), begin the checkpoint. */
        if (leader && !picked_up) {
            WT_WITH_CHECKPOINT_LOCK(session, ret = __disagg_begin_checkpoint(session));
            WT_ERR_MSG_CHK(session, ret, "Failed to begin a new checkpoint");
        }

        /*
         * If the picked-up checkpoint predates the write generation high-water mark in the
         * checkpoint metadata (an upgrade), a leader derives the base write generation by scanning
         * the local metadata. This runs at startup, before any data is written and before any tree
         * opens for the role, so the scanned generations all belong to earlier runs and the base
         * write generation correctly marks the boundary above their transaction ids.
         */
        if (leader && conn->disaggregated_storage.base_write_gen_missing) {
            WT_ERR(__wt_meta_correct_base_write_gen(session));
            __wt_atomic_store_uint64_relaxed(&conn->max_write_gen,
              WT_MAX(__wt_atomic_load_uint64_relaxed(&conn->max_write_gen),
                __wt_atomic_load_uint64_relaxed(&conn->base_write_gen)));
            conn->disaggregated_storage.base_write_gen_missing = false;
        }

        WT_ERR(__wt_config_gets(session, cfg, "page_delta.internal_page_delta", &cval));
        if (cval.val != 0)
            F_SET(&conn->page_delta, WT_INTERNAL_PAGE_DELTA);

        WT_ERR(__wt_config_gets(session, cfg, "page_delta.leaf_page_delta", &cval));
        if (cval.val != 0)
            F_SET(&conn->page_delta, WT_LEAF_PAGE_DELTA);

        WT_ERR(__wt_config_gets(session, cfg, "disaggregated.lose_all_my_data", &cval));
        if (cval.val != 0)
            F_SET(&conn->disaggregated_storage, WT_DISAGG_NO_LOCAL_DURABILITY);

        /*
         * Get the percentage of a page size that a delta must be less than in order to write that
         * delta (instead of just giving up and writing the full page).
         */
        WT_ERR(__wt_config_gets(session, cfg, "page_delta.delta_pct", &cval));
        if (cval.len > 0 && cval.val >= 0)
            conn->page_delta.delta_pct = (uint32_t)cval.val;

        WT_ERR(__wt_config_gets(session, cfg, "page_delta.delta_pct_of_target_page_size", &cval));
        if (cval.val)
            F_SET(&conn->page_delta, WT_DELTA_PCT_OF_TARGET_PAGE_SIZE);

        /* Get the threshold fraction of keys removed from the disk image to force a full page. */
        WT_ERR(__wt_config_gets(session, cfg, "page_delta.delete_pct", &cval));
        if (cval.len > 0 && cval.val >= 0)
            conn->page_delta.delete_pct = (uint32_t)cval.val;

        /* Get the maximum number of consecutive deltas allowed for a single page. */
        WT_ERR(__wt_config_gets(session, cfg, "page_delta.max_consecutive_delta", &cval));
        if (cval.len > 0 && cval.val >= 0)
            conn->page_delta.max_consecutive_delta = (uint32_t)cval.val;

        /* Get the number of threads used to drain the ingest tables. */
        WT_ERR(__wt_config_gets(session, cfg, "disaggregated.drain_threads", &cval));
        if (cval.len > 0 && cval.val >= 0)
            conn->layered_drain_data.thread_count = (uint32_t)cval.val;

        /* A follower gets a server adopting deferred checkpoints. */
        if (!leader)
            WT_ERR(__wti_disagg_deferred_pickup_server_create(session));
    }

err:
    __wt_buf_free(session, &complete_checkpoint_meta);

    /* Dump available logged errors into the event handler to ease debugging. */
    if (ret != 0)
        __wt_error_log_to_handler(session);

    /*
     * A failure during a role transition leaves the node in an inconsistent half-transitioned
     * state, including a failure to adopt the checkpoint the new role must continue from.
     */
    if (ret != 0 && reconfig && !was_leader && leader)
        return (__wt_panic(session, ret, "failed to step-up as primary"));
    if (ret != 0 && reconfig && was_leader && !leader)
        return (__wt_panic(session, ret, "failed to step-down as primary"));
    return (ret);
}

/*
 * __wt_conn_is_disagg --
 *     Check whether the connection uses disaggregated storage.
 */
bool
__wt_conn_is_disagg(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DISAGGREGATED_STORAGE *disagg;

    conn = S2C(session);
    disagg = &conn->disaggregated_storage;

    return (disagg->page_log_meta != NULL);
}

/*
 * __wt_disagg_has_picked_up_checkpoint --
 *     Return whether this connection is using disaggregated storage and has picked up a checkpoint.
 */
bool
__wt_disagg_has_picked_up_checkpoint(WT_SESSION_IMPL *session)
{
    WT_DISAGGREGATED_STORAGE *disagg = &S2C(session)->disaggregated_storage;

    return (__wt_conn_is_disagg(session) &&
      __wt_atomic_load_uint64_acquire(&disagg->last_checkpoint_meta_lsn) != WT_DISAGG_LSN_NONE);
}

/*
 * __remove_or_fail_local_wt_file --
 *     Remove a local WiredTiger file or fail with EEXIST, depending on the configured action.
 */
static int
__remove_or_fail_local_wt_file(WT_SESSION_IMPL *session, const char *fname, bool fail)
{
    if (fail)
        WT_RET_MSG(session, EEXIST,
          "Disaggregated storage requires a clean directory, but found WiredTiger file %s: "
          "use 'disaggregated.local_files_action=delete' to remove it.",
          fname);

    __wt_verbose_warning(
      session, WT_VERB_METADATA, "Removing local file due to disagg mode: %s", fname);
    WT_RET(__wt_fs_remove(session, fname, false, false));

    return (0);
}

/*
 * __ensure_clean_startup_dir --
 *     Check for local files in a directory that need to be removed before starting in disaggregated
 *     mode.
 */
static int
__ensure_clean_startup_dir(WT_SESSION_IMPL *session, const char *dir, bool fail)
{
    WT_DECL_RET;

    if (*dir != '\0') {
        bool exists;
        WT_RET(__wt_fs_exist(session, dir, &exists));
        if (!exists)
            return (0); /* Nothing to do, directory does not exist. */
    }

    u_int file_count = 0;
    char **files = NULL;
    WT_ERR(__wt_fs_directory_list(session, dir, "", &files, &file_count));

    if (file_count <= 0)
        goto err;

#ifndef MAXPATHLEN
#define MAXPATHLEN 1024
#endif

#ifndef _WIN32
    { /* Limit the scope of big local stack variables. */
        char cwd[MAXPATHLEN];
        if (getcwd(cwd, MAXPATHLEN) == NULL) {
            cwd[0] = '?';
            cwd[1] = '\0';
        }
        __wt_verbose_debug1(session, WT_VERB_METADATA,
          "Found %u local files in directory <%s> -> <%s>:", file_count, cwd, dir);
    }
#endif

    for (u_int i = 0; i < file_count; i++) {
        /* Build full file name */
        char full_path_buf[MAXPATHLEN];
        char *full_path;
        if (dir[0] != '\0') {
            WT_ERR(__wt_snprintf(full_path_buf, sizeof(full_path_buf), "%s%s%s", dir,
              __wt_path_separator(), files[i]));
            full_path = full_path_buf;
        } else
            full_path = files[i];

        struct stat sb;
        if (stat(full_path, &sb) == 0) {
            __wt_verbose_debug1(session, WT_VERB_METADATA,
              "File:  %s: size=%" WT_SIZET_FMT " mode=%03o uid=%u gid=%u mtime=%s", full_path,
              (size_t)sb.st_size, (u_int)sb.st_mode & 0777, (u_int)sb.st_uid, (u_int)sb.st_gid,
              ctime(&sb.st_mtime));
        } else
            __wt_verbose_debug1(
              session, WT_VERB_METADATA, "  %s: stat failed: %s", full_path, strerror(errno));

        /*
         * Delete any WiredTiger files to prevent reading them during startup. But keep
         * WiredTiger.lock as a safety mechanism.
         *
         * Prevent deleting stat files since they can be useful for debugging.
         */
        if (WT_PREFIX_MATCH(files[i], "WiredTiger") && !WT_STREQ(files[i], WT_SINGLETHREAD) &&
          !WT_PREFIX_MATCH(files[i], "WiredTigerStat"))
            WT_ERR(__remove_or_fail_local_wt_file(session, full_path, fail));
        else if (WT_SUFFIX_MATCH(files[i], ".wt") || WT_URI_IS_INGEST(files[i]) ||
          WT_URI_IS_STABLE(files[i]))
            /*
             * Delete all normal tables since they are not usable without metadata anyway.
             *
             * Delete ingest and stable tables as they are not guaranteed to be consistent. If they
             * are not deleted now, the files will be renamed and kept around - someone will have to
             * clean them up later.
             */
            WT_ERR(__remove_or_fail_local_wt_file(session, full_path, fail));
        else
            __wt_verbose_debug1(session, WT_VERB_METADATA, "Keeping local file: %s", full_path);
    }

err:
    WT_TRET(__wt_fs_directory_list_free(session, &files, file_count));
    return (ret);
}

/*
 * __wti_ensure_clean_startup_dir --
 *     Check for local files that need to be removed before starting in disaggregated mode.
 *
 * Disaggregated storage needs to start with a clean directory, for now wipe out the directory if
 *     starting in disaggregated storage mode. Eventually this should not be necessary but at the
 *     moment WiredTiger will generate local files in disaggregated storage mode, and MongoDB
 *     expects to be able to restart without files being present.
 *
 * FIXME-WT-15163: Revisit what files get written and what needs to be deleted.
 */
int
__wti_ensure_clean_startup_dir(WT_SESSION_IMPL *session, const char *cfg[])
{
    WT_CONFIG_ITEM cval;
    WT_DECL_RET;

    /*
     * FIXME-WT-14721: As it stands, __wt_conn_is_disagg only works after we have metadata access,
     * which depends on having run recovery, so the config hack is the simplest way to break that
     * dependency.
     */
    WT_RET(__wt_config_gets(session, cfg, "disaggregated.page_log", &cval));
    if (cval.len == 0)
        return (0); /* Not in disaggregated mode, nothing to do. */
    WT_RET(__wt_config_gets(session, cfg, "disaggregated.lose_all_my_data", &cval));
    if (cval.val == 0)
        return (0);

    /*
     * Possible actions for local files are: fail, delete, ignore.
     *
     * A reasonable default for Disagg would be to delete all local WT-related files, since they can
     * be in an inconsistent state anyway. Since this only works together with the
     * "lose_all_my_data" option, it's considered to be safe enough to be triggered by accident.
     */
    bool fail;
    WT_RET(__wt_config_gets(session, cfg, "disaggregated.local_files_action", &cval));
    if (WT_CONFIG_LIT_MATCH("fail", cval))
        fail = true;
    else if (WT_CONFIG_LIT_MATCH("ignore", cval))
        return (0);
    else
        fail = false; /* Default: delete */

    /* Delete from home directory. */
    WT_RET(__ensure_clean_startup_dir(session, "", fail));

    /*
     * Delete from log directory.
     *
     * Since log manager is not initialized yet, read directly from config.
     */
    const char *log_path;
    WT_RET(__wt_config_gets(session, cfg, "log.path", &cval));
    if (cval.len > 0 && !(cval.len == 1 && cval.str[0] == '.')) {
        WT_RET(__wt_strndup(session, cval.str, cval.len, &log_path));
        ret = __ensure_clean_startup_dir(session, log_path, fail);
        __wt_free(session, log_path);
    }

    return (ret);
}

/*
 * __wti_disagg_destroy --
 *     Shut down disaggregated storage.
 */
int
__wti_disagg_destroy(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_DISAGGREGATED_STORAGE *disagg;

    conn = S2C(session);
    disagg = &conn->disaggregated_storage;

    WT_TRET(__wti_disagg_deferred_pickup_server_destroy(session));
    /* Single-threaded teardown: no session can be signaling the server any longer. */
    __wt_cond_destroy(session, &disagg->deferred_pickup_cond);

    /* Remove the list of URIs for which we still need to update metadata entries. */
    __disagg_shared_metadata_queue_clear(session);

    /* Close the metadata handles. */
    if (disagg->page_log_meta != NULL) {
        WT_TRET(disagg->page_log_meta->plh_close(disagg->page_log_meta, &session->iface));
        disagg->page_log_meta = NULL;
    }

    /* Close the key provider handle. */
    if (disagg->page_log_key_provider != NULL) {
        WT_TRET(
          disagg->page_log_key_provider->plh_close(disagg->page_log_key_provider, &session->iface));
        disagg->page_log_key_provider = NULL;
    }

    __wt_free(session, disagg->last_checkpoint_root);
    __wti_disagg_clear_deferred_checkpoint_all(session);
    __wt_free(session, disagg->page_log);
    return (ret);
}

/*
 * __wt_disagg_advance_checkpoint --
 *     Advance to the next checkpoint. If the current checkpoint is 0, just start the next one.
 */
int
__wt_disagg_advance_checkpoint(WT_SESSION_IMPL *session, bool ckpt_success)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_ITEM(meta);
    WT_DECL_RET;
    WT_DISAGGREGATED_STORAGE *disagg;
    WT_PAGE_LOG_COMPLETE_CHECKPOINT_ARGS complete_args;
    wt_timestamp_t checkpoint_timestamp;
    uint64_t meta_lsn;
    uint32_t meta_checksum;
    char ts_string[WT_TS_INT_STRING_SIZE];

    conn = S2C(session);
    disagg = &conn->disaggregated_storage;
    WT_CLEAR(complete_args);

    WT_ASSERT_SPINLOCK_OWNED(session, &conn->checkpoint_lock);

    /* Only the leader can advance the global checkpoint. */
    if (disagg->npage_log == NULL ||
      !__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader))
        return (0);

    WT_RET(__wt_scr_alloc(session, 0, &meta));

    /* Get the checksum of the metadata page. This access is protected by the checkpoint lock. */
    meta_checksum = conn->disaggregated_storage.last_checkpoint_meta_checksum;

    /* The following accesses are read from atomic variables. */
    meta_lsn =
      __wt_atomic_load_uint64_acquire(&conn->disaggregated_storage.last_checkpoint_meta_lsn);
    checkpoint_timestamp =
      __wt_atomic_load_uint64_acquire(&conn->disaggregated_storage.cur_checkpoint_timestamp);
    WT_ASSERT(session, meta_lsn > 0); /* The metadata page should be written by now. */

    if (ckpt_success) {
        /*
         * When stable tombstone encoding is off, raise the minimum reader version: a node that
         * would still strip the escape byte refuses this checkpoint, and readers derive the
         * encoding mode from the compatible version.
         */
        bool stable_encoding =
          F_ISSET(&conn->disaggregated_storage, WT_DISAGG_STABLE_TOMBSTONE_ENCODING);
        int compatible_version = stable_encoding ?
          WT_DISAGG_CHECKPOINT_META_COMPATIBLE_VERSION :
          WT_DISAGG_CHECKPOINT_META_VERSION_STABLE_UNENCODED;

        /*
         * Important: To keep testing simple, keep the metadata to be a valid configuration string
         * without quotation marks or escape characters.
         */
        WT_ERR_MSG_CHK(session,
          __wt_buf_fmt(session, meta,
            "metadata_lsn=%" PRIu64 ",metadata_checksum=%" PRIx32 ",database_size=%" PRIu64
            ",version=%d,compatible_version=%d",
            meta_lsn, meta_checksum, conn->disaggregated_storage.database_size,
            WT_DISAGG_CHECKPOINT_META_VERSION, compatible_version),
          "Failed to format checkpoint metadata");

        complete_args.checkpoint_id = 0;
        complete_args.checkpoint_timestamp = checkpoint_timestamp;
        complete_args.checkpoint_metadata = meta;
        complete_args.checkpoint_oldest_timestamp =
          conn->disaggregated_storage.last_checkpoint_oldest_timestamp;
        complete_args.lsn = 0;
        WT_ERR_MSG_CHK(session,
          disagg->npage_log->page_log->pl_complete_checkpoint(
            disagg->npage_log->page_log, &session->iface, &complete_args),
          "Failed to complete checkpoint");

        /*
         * A successful completion names the checkpoint, and an abandon needs that LSN to bound what
         * it discards.
         */
        WT_ASSERT_ALWAYS(session, complete_args.lsn != WT_DISAGG_LSN_NONE,
          "The page log must return the LSN at which the checkpoint completed");
        disagg->last_checkpoint_lsn = complete_args.lsn;

        __wt_atomic_store_uint64_release(
          &conn->disaggregated_storage.last_checkpoint_timestamp, checkpoint_timestamp);

        __wt_verbose_debug1(session, WT_VERB_DISAGGREGATED_STORAGE,
          "Completed disaggregated storage checkpoint: lsn=%" PRIu64 ", timestamp=%" PRIu64 " %s",
          meta_lsn, checkpoint_timestamp,
          __wt_timestamp_to_string(checkpoint_timestamp, ts_string));
    } else
        __wt_verbose_warning(session, WT_VERB_DISAGGREGATED_STORAGE,
          "Checkpoint completion skipped due to unsuccessful checkpoint: lsn=%" PRIu64
          ", timestamp=%" PRIu64 " %s",
          meta_lsn, checkpoint_timestamp,
          __wt_timestamp_to_string(checkpoint_timestamp, ts_string));

    WT_ERR_MSG_CHK(session, __disagg_begin_checkpoint(session), "Failed to begin a new checkpoint");

err:
    __wt_scr_free(session, &meta);
    return (ret);
}

#ifdef HAVE_UNITTEST

/*
 * __ut_layered_create_missing_stable_table --
 *     Unit test wrapper for __layered_create_missing_stable_table.
 */
int
__ut_layered_create_missing_stable_table(
  WT_SESSION_IMPL *session, const char *uri, const char *layered_cfg, const char *stable_create_cfg)
{
    return (__layered_create_missing_stable_table(session, uri, layered_cfg, stable_create_cfg));
}

#endif
