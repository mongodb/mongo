/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

/*
 * When returning an error, we need to restore the cursor to a valid state, the upper-level cursor
 * code is likely to retry. This structure and the associated functions are used save and restore
 * the cursor state.
 */
typedef struct {
    WT_ITEM key;
    WT_ITEM value;
    uint64_t recno;
    uint64_t flags;
} WT_CURFILE_STATE;

/*
 * __btcur_bounds_contains_key --
 *     Determine if a given key is within the bounds set on a cursor.
 */
static int
__btcur_bounds_contains_key(WT_SESSION_IMPL *session, WT_CURSOR *cursor, WT_ITEM *key,
  uint64_t recno, bool *key_out_of_boundsp, bool *upperp)
{
    *key_out_of_boundsp = false;

    if (!WT_CURSOR_BOUNDS_SET(cursor))
        return (0);

    if (upperp != NULL)
        *upperp = false;

    WT_ASSERT_ALWAYS(session, key != NULL || recno != WT_RECNO_OOB,
      "A valid key or recno must be provided when comparing bounds.");
    if (F_ISSET(cursor, WT_CURSTD_BOUND_LOWER))
        WT_RET(__wt_compare_bounds(session, cursor, key, recno, false, key_out_of_boundsp));

    if (!(*key_out_of_boundsp) && F_ISSET(cursor, WT_CURSTD_BOUND_UPPER)) {
        WT_RET(__wt_compare_bounds(session, cursor, key, recno, true, key_out_of_boundsp));
        if (*key_out_of_boundsp && upperp != NULL)
            *upperp = true;
    }
    return (0);
}

/*
 * __btcur_bounds_search_near_reposition --
 *     This function validates whether a given key is within the provided cursor bounds. If not the
 *     search near key is updated to the nearest bound.
 */
static int
__btcur_bounds_search_near_reposition(
  WT_SESSION_IMPL *session, WT_CURSOR_BTREE *cbt, int *reposition_exactp)
{
    WT_CURSOR *cursor;
    bool key_out_of_bounds, upper;

    cursor = &cbt->iface;
    key_out_of_bounds = upper = false;

    /*
     * Suppose a caller calls with the search key set to the lower bound but also specifies that the
     * lower bound isn't inclusive. We cannot know which key to set the lower bound to so we would
     * set it to the lower bound. The same is true for the upper bound. We can optimize for this
     * scenario by either disabling and re-enabling the flags or passing a boolean to the key within
     * bounds calls. However for the time being we will leave it as is as it is unlikely to present
     * a performance issue.
     */
    WT_RET(__btcur_bounds_contains_key(
      session, cursor, &cursor->key, cursor->recno, &key_out_of_bounds, &upper));

    if (key_out_of_bounds) {
        __wt_cursor_set_raw_key(cursor, upper ? &cursor->upper_bound : &cursor->lower_bound);
        /*
         * Given that we have positioned the cursor on either of the upper or lower bounds we can
         * determine the "exact" return argument. If we positioned at the upper bound then any key
         * we find must be less than or equal to that bound which is guaranteed to be less than the
         * original search near key. The reverse holds true for the lower bound.
         */
        *reposition_exactp = upper ? -1 : 1;
        WT_STAT_CONN_DSRC_INCR(session, cursor_bounds_search_near_repositioned_cursor);
    }
    return (0);
}

/*
 * __cursor_state_save --
 *     Save the cursor's external state.
 */
static WT_INLINE void
__cursor_state_save(WT_CURSOR *cursor, WT_CURFILE_STATE *state)
{
    WT_ITEM_SET(state->key, cursor->key);
    WT_ITEM_SET(state->value, cursor->value);
    state->recno = cursor->recno;
    state->flags = cursor->flags;
}

/*
 * __cursor_state_restore --
 *     Restore the cursor's external state.
 */
static WT_INLINE void
__cursor_state_restore(WT_CURSOR *cursor, WT_CURFILE_STATE *state)
{
    if (F_ISSET(state, WT_CURSTD_KEY_EXT))
        WT_ITEM_SET(cursor->key, state->key);
    if (F_ISSET(state, WT_CURSTD_VALUE_EXT))
        WT_ITEM_SET(cursor->value, state->value);
    cursor->recno = state->recno;
    F_CLR(cursor, WT_CURSTD_KEY_INT | WT_CURSTD_VALUE_INT);
    F_SET(cursor, F_MASK(state, WT_CURSTD_KEY_EXT | WT_CURSTD_VALUE_EXT));
}

/*
 * __cursor_page_pinned --
 *     Return if we have a page pinned.
 */
static WT_INLINE bool
__cursor_page_pinned(WT_CURSOR_BTREE *cbt, bool search_operation)
{
    WT_CURSOR *cursor;
    WT_SESSION_IMPL *session;

    cursor = &cbt->iface;
    session = CUR2S(cbt);

    /*
     * Check the page active flag, asserting the page reference with any external key.
     */
    if (!F_ISSET(cbt, WT_CBT_ACTIVE)) {
        WT_ASSERT(session, cbt->ref == NULL && !F_ISSET(cursor, WT_CURSTD_KEY_INT));
        return (false);
    }

    /*
     * Check if the key references an item on a page. When returning from search, the page is pinned
     * and the key is internal. After the application sets a key, the key becomes external. For the
     * search and search-near operations, we assume locality and check any pinned page first on each
     * new search operation. For operations other than search and search-near, check if we have an
     * internal key. If the page is pinned and we're pointing into the page, we don't need to search
     * at all, we can proceed with the operation. However, if the key has been set, that is, it's an
     * external key, we're going to have to do a full search.
     */
    if (!search_operation && !F_ISSET(cursor, WT_CURSTD_KEY_INT))
        return (false);

    /*
     * FIXME-WT-5147 No fast-path searches at read-committed isolation. Underlying transactional
     * functions called by the fast and slow path search code handle transaction IDs differently,
     * resulting in different search results at read-committed isolation. This makes no difference
     * for the update functions, but in the case of a search, we will see different results based on
     * the cursor's initial location.
     */
    if (search_operation && session->txn->isolation == WT_ISO_READ_COMMITTED)
        return (false);

    /*
     * Fail if the page is flagged for forced eviction (so we periodically release pages grown too
     * large).
     *
     * If we are resolving a prepared transaction we cannot release the page otherwise validating
     * whether we correctly resolved the transaction becomes hard. It is easier to skip this check
     * in that instance.
     */
    if (__wt_evict_page_is_soon(cbt->ref->page) && !F_ISSET(session->txn, WT_TXN_PREPARE))
        return (false);

    return (true);
}

/*
 * __cursor_size_chk --
 *     Return if an inserted item is too large.
 */
static WT_INLINE int
__cursor_size_chk(WT_SESSION_IMPL *session, WT_ITEM *kv)
{
    WT_BTREE *btree = S2BT(session);
    WT_BM *bm = btree->bm;
    WT_DECL_RET;

    /* Don't waste effort, 1GB is always cool. */
    if (kv->size <= WT_GIGABYTE)
        return (0);

    /* Check what we are willing to store in the tree. */
    if (kv->size > WT_BTREE_MAX_OBJECT_SIZE)
        WT_RET_MSG(session, EINVAL,
          "item size of %" WT_SIZET_FMT
          " exceeds the maximum supported WiredTiger size of %" PRIu32,
          kv->size, WT_BTREE_MAX_OBJECT_SIZE);

    /* Check what the block manager can actually write. */
    size_t size = kv->size;
    if ((ret = bm->write_size(bm, session, &size)) != 0)
        WT_RET_MSG(
          session, ret, "item size of %" WT_SIZET_FMT " refused by block manager", kv->size);

    return (0);
}

/*
 * The most a key and value cell can add to the item itself in a disaggregated page: a descriptor
 * byte and a packed size for each cell, and a packed time window on the value.
 */
#define WT_DISAGG_ITEM_CELL_RESERVE   \
    (2 * (1 + WT_INTPACK64_MAXSIZE) + \
      (sizeof(WT_TIME_WINDOW) / sizeof(uint64_t)) * WT_INTPACK64_MAXSIZE)

/*
 * The most the history store adds to a key and value when it saves an update: the history store key
 * (WT_HS_KEY_FORMAT, "IuQQ") has four packed integers around the user key (the btree ID, the user
 * key's length, the start timestamp and a counter) and the history store value (WT_HS_VALUE_FORMAT,
 * "QQQu") has three around the user value (the stop and durable timestamps and the update type),
 * since the trailing "u" has no length. The history store is written without going through this
 * check, so the item has to leave room for its own history store record.
 */
#define WT_DISAGG_HS_RECORD_RESERVE (7 * WT_INTPACK64_MAXSIZE)

/*
 * __cursor_disagg_size_chk --
 *     Return if a key and value are too large to fit in a single disaggregated page.
 */
static WT_INLINE int
__cursor_disagg_size_chk(WT_SESSION_IMPL *session, const WT_ITEM *key, const WT_ITEM *value)
{
    WT_BTREE *btree = S2BT(session);
    WT_BM *bm = btree->bm;
    size_t kv_size, size;

    if (!F_ISSET(btree, WT_BTREE_DISAGGREGATED))
        return (0);

    kv_size = value->size + (btree->type == BTREE_ROW ? key->size : 0);

    /* Add the room for the history store record and the cells, then the page and block headers. */
    size = kv_size + WT_DISAGG_HS_RECORD_RESERVE + WT_DISAGG_ITEM_CELL_RESERVE;
    WT_RET(bm->write_size(bm, session, &size));

    if (size > WT_BLOCK_DISAGG_MAX_WRITE_SIZE) {
        WT_STAT_CONN_DSRC_INCR(session, cursor_write_exceeds_disagg_page_limit);
        WT_RET_MSG(session, EINVAL,
          "key and value size of %" WT_SIZET_FMT
          " bytes exceeds the maximum size of a disaggregated page of %d bytes",
          kv_size, (int)WT_BLOCK_DISAGG_MAX_WRITE_SIZE);
    }
    return (0);
}

/*
 * __cursor_valid_insert --
 *     Check the insert list for a valid update.
 */
static int
__cursor_valid_insert(WT_CURSOR_BTREE *cbt, WT_ITEM *key, bool *valid, bool check_bounds)
{
    WT_SESSION_IMPL *session = CUR2S(cbt);
    bool key_out_of_bounds = false;

    if (cbt->ins == NULL)
        return (0);

    if (check_bounds && WT_CURSOR_BOUNDS_SET(&cbt->iface)) {
        /* Get the insert list key. */
        if (key == NULL && CUR2BT(cbt)->type == BTREE_ROW) {
            WT_ITEM tmp_key;
            tmp_key.data = WT_INSERT_KEY(cbt->ins);
            tmp_key.size = WT_INSERT_KEY_SIZE(cbt->ins);
            WT_RET(__btcur_bounds_contains_key(
              session, &cbt->iface, &tmp_key, WT_RECNO_OOB, &key_out_of_bounds, NULL));
        } else
            WT_RET(__btcur_bounds_contains_key(
              session, &cbt->iface, key, cbt->recno, &key_out_of_bounds, NULL));

        /* The key we found is out of bounds. */
        if (key_out_of_bounds)
            return (0);
    }

    if (CUR2BT(cbt)->type == BTREE_ROW)
        WT_RET(__wt_txn_read_upd_list(session, cbt, cbt->ins->upd));
    else
        WT_RET(__wt_txn_read_upd_list(session, cbt, cbt->ins->upd));

    *valid =
      cbt->upd_value->type != WT_UPDATE_INVALID && cbt->upd_value->type != WT_UPDATE_TOMBSTONE;
    return (0);
}

/*
 * __cursor_valid_ondisk --
 *     Check the on-disk value or history store for a valid update.
 */
static int
__cursor_valid_ondisk(WT_CURSOR_BTREE *cbt, WT_ITEM *key, WT_UPDATE *upd, bool *valid)
{
    WT_SESSION_IMPL *session;

    session = CUR2S(cbt);

    /*
     * Check for an on-disk value or in the history store, passing in any update.
     *
     * Potentially checking an update chain twice (both here, and above if the insert list is set in
     * the case of column-store), isn't a mistake. In a modify chain, if rollback-to-stable recovers
     * a history store record into the update list, the base update may be in the update list and we
     * must use it rather than falling back to the on-disk value as the base update.
     */
    WT_RET(__wt_txn_read(session, cbt, key, cbt->recno, upd));
    *valid =
      cbt->upd_value->type != WT_UPDATE_INVALID && cbt->upd_value->type != WT_UPDATE_TOMBSTONE;
    return (0);
}

/*
 * __cursor_valid_row --
 *     Determine if a valid update is being referenced by the cursor for row-store.
 */
static int
__cursor_valid_row(WT_CURSOR_BTREE *cbt, bool *valid, bool check_bounds)
{
    WT_DECL_ITEM(key);
    WT_PAGE *page;
    WT_SESSION_IMPL *session;
    WT_UPDATE *upd;
    bool key_out_of_bounds;

    *valid = false;
    session = CUR2S(cbt);
    upd = NULL;
    page = cbt->ref->page;
    key_out_of_bounds = false;

    /* For all row-store cases we can extract the key from cbt->tmp if the compare value is zero. */
    if (cbt->compare == 0 && cbt->tmp != NULL)
        key = cbt->tmp;

    /*
     * In the case of row-store, an insert object implies ignoring any page objects, no insert
     * object can have the same key as an on-page object.
     *
     * For row-store:
     *	if there's an insert object:
     *		if there's a visible update:
     *			exact match
     *		else
     *			no exact match
     *	else
     *		use the on-page object (which may have an associated update object that may or may
     *		not be visible to us). If there are no entries, exit.
     */
    WT_RET(__cursor_valid_insert(cbt, key, valid, check_bounds));
    if (*valid || cbt->ins != NULL || page->entries == 0)
        return (0);

    /*
     * In case of prepare conflict, the slot might not have a valid value, if the update in the
     * insert list of a new page scanned is in prepared state.
     */
    WT_ASSERT(session, cbt->slot == UINT32_MAX || cbt->slot < page->entries);

    /*
     * The key can be NULL only when we didn't find an exact match, copy the search found key into
     * the temporary buffer for further use.
     */
    if (key == NULL) {
        WT_RET(__wt_row_leaf_key(session, page, &page->pg_row[cbt->slot], cbt->tmp, true));
        key = cbt->tmp;
    }
    if (check_bounds) {
        WT_RET(__btcur_bounds_contains_key(
          session, &cbt->iface, key, WT_RECNO_OOB, &key_out_of_bounds, NULL));
        /* The key we found is out of bounds. */
        if (key_out_of_bounds)
            return (0);
    }

    /* Check for an update. */
    upd = (page->modify != NULL && page->modify->mod_row_update != NULL) ?
      page->modify->mod_row_update[cbt->slot] :
      NULL;

    return (__cursor_valid_ondisk(cbt, key, upd, valid));
}

/*
 * __cursor_valid_col --
 *     Determine if a valid update is being referenced by the cursor for col-store.
 */
static int
__cursor_valid_col(WT_CURSOR_BTREE *cbt, bool *valid, bool check_bounds)
{
    WT_CELL *cell;
    WT_COL *cip;
    WT_PAGE *page;
    WT_SESSION_IMPL *session;
    WT_UPDATE *upd;
    bool key_out_of_bounds;

    *valid = false;
    key_out_of_bounds = false;
    session = CUR2S(cbt);
    page = cbt->ref->page;
    upd = NULL;

    /*
     * Column-store is more complicated than row-store because an insert object can have the same
     * key as an on-page object: updates to column-store rows are insert/object pairs, and an
     * invisible update isn't the end as there may be an on-page object that is visible.
     *
     * For column-store:
     *	if there's an insert object:
     *		if there's a visible update:
     *			exact match
     *		else if the on-page object's key matches the insert key
     *			use the on-page object
     *	else
     *		use the on-page object
     */
    WT_RET(__cursor_valid_insert(cbt, NULL, valid, check_bounds));
    if (*valid)
        return (0);

    /* The search function doesn't check for empty pages. */
    if (page->entries == 0)
        return (0);
    /*
     * In case of prepare conflict, the slot might not have a valid value, if the update in the
     * insert list of a new page scanned is in prepared state.
     */
    WT_ASSERT(session, cbt->slot == UINT32_MAX || cbt->slot < page->entries);

    /*
     * Column-store updates are stored as "insert" objects. If search returned an insert object we
     * can't return, the returned on-page object must be checked for a match. The flag tells us
     * whether the insert was actually an append to allow skipping the on-disk check. Note that
     * appends can't have history store content. This is true both for "real" appends at the end of
     * the tree and also for appends that are filling in truncated gaps in the middle of the tree;
     * the gap only appears after the truncation becomes globally visible and at that point by
     * definition nothing older can be accessible.
     */
    if (cbt->ins != NULL && !F_ISSET(cbt, WT_CBT_VAR_ONPAGE_MATCH))
        return (0);

    /*
     * Although updates would have appeared as an "insert" objects, variable-length column store
     * deletes are written into the backing store; check the cell for a record already deleted when
     * read.
     */
    cip = &page->pg_var[cbt->slot];
    cell = WT_COL_PTR(page, cip);
    if (__wt_cell_type(cell) == WT_CELL_DEL)
        return (0);

    if (check_bounds) {
        WT_RET(__btcur_bounds_contains_key(
          session, &cbt->iface, NULL, cbt->recno, &key_out_of_bounds, NULL));
        /* The key value pair we were trying to return weren't within the given bounds. */
        if (key_out_of_bounds)
            return (0);
    }

    /*
     * Check for an update. For column store, modifications are handled with insert lists, so an
     * insert can have the same key as an on-page or history store object. Setting update here, even
     * after checking the insert list above, is correct, see the comment below for details.
     */
    upd = cbt->ins ? cbt->ins->upd : NULL;

    return (__cursor_valid_ondisk(cbt, NULL, upd, valid));
}

/*
 * __wti_cursor_valid --
 *     Return if the cursor references a valid key/value pair.
 */
int
__wti_cursor_valid(WT_CURSOR_BTREE *cbt, bool *valid, bool check_bounds)
{
    *valid = false;

    /* If the cursor is operating in key only mode we don't need to do any more work. */
    if (F_ISSET(&cbt->iface, WT_CURSTD_KEY_ONLY)) {
        *valid = true;
        return (0);
    }

    /*
     * We may be pointing to an insert object, and we may have a page with existing entries. Insert
     * objects always have associated update objects (the value). Any update object may be deleted,
     * or invisible to us. In the case of an on-page entry, it may also be invisible to us.
     *
     * Unfortunately, the objects we might have and their relationships are different for the
     * underlying page types.
     */
    switch (CUR2BT(cbt)->type) {
    case BTREE_COL_VAR:
        WT_RET(__cursor_valid_col(cbt, valid, check_bounds));
        break;
    case BTREE_ROW:
        WT_RET(__cursor_valid_row(cbt, valid, check_bounds));
        break;
    }

    return (0);
}

/*
 * __cursor_col_search --
 *     Column-store search from a cursor.
 */
static WT_INLINE int
__cursor_col_search(WT_CURSOR_BTREE *cbt, WT_REF *leaf, bool *leaf_foundp)
{
    WT_DECL_RET;
    WT_SESSION_IMPL *session;

    session = CUR2S(cbt);

#ifdef HAVE_DIAGNOSTIC
    /*
     * Turn off cursor-order checks in all cases on search. The search/search-near functions turn
     * them back on after a successful search.
     */
    __wt_cursor_key_order_reset(cbt);
#endif

    WT_WITH_PAGE_INDEX(
      session, ret = __wt_col_search(cbt, cbt->iface.recno, leaf, false, leaf_foundp));
    return (ret);
}

/*
 * __cursor_row_search --
 *     Row-store search from a cursor.
 */
static WT_INLINE int
__cursor_row_search(WT_CURSOR_BTREE *cbt, bool insert, WT_REF *leaf, bool *leaf_foundp)
{
    WT_DECL_RET;
    WT_SESSION_IMPL *session;

    session = CUR2S(cbt);

#ifdef HAVE_DIAGNOSTIC
    /*
     * Turn off cursor-order checks in all cases on search. The search/search-near functions turn
     * them back on after a successful search.
     */
    __wt_cursor_key_order_reset(cbt);
#endif

    WT_WITH_PAGE_INDEX(
      session, ret = __wt_row_search(cbt, &cbt->iface.key, insert, leaf, false, leaf_foundp));
    return (ret);
}

/*
 * __cursor_search --
 *     Search from a cursor.
 */
static WT_INLINE int
__cursor_search(WT_CURSOR_BTREE *cbt, WT_REF *leaf, bool *leaf_foundp, bool insert)
{
    WT_BTREE *btree = CUR2BT(cbt);

    if (btree->type == BTREE_COL_VAR)
        return (__cursor_col_search(cbt, leaf, leaf_foundp));
    return (__cursor_row_search(cbt, insert, leaf, leaf_foundp));
}

/*
 * __cursor_modify --
 *     Modify from a cursor.
 */
static WT_INLINE int
__cursor_modify(WT_CURSOR_BTREE *cbt, const WT_ITEM *value, u_int modify_type)
{
    WT_BTREE *btree = CUR2BT(cbt);
    if (btree->type == BTREE_COL_VAR)
        return (__wt_col_modify(cbt, cbt->iface.recno, value, NULL, modify_type, false, false));
    return (__wt_row_modify(cbt, &cbt->iface.key, value, NULL, modify_type, false, false));
}

/*
 * __cursor_truncate_nontxn --
 *     Non-transactional remove for truncate: insert a globally visible tombstone.
 */
static WT_INLINE int
__cursor_truncate_nontxn(WT_CURSOR_BTREE *cbt, const WT_ITEM *value, u_int modify_type)
{
    WT_BTREE *btree = CUR2BT(cbt);
    WT_DECL_RET;
    WT_SESSION_IMPL *session = CUR2S(cbt);
    WT_UPDATE *tombstone;

    WT_UNUSED(value);
    WT_UNUSED(modify_type);
    WT_ASSERT(session, modify_type == WT_UPDATE_TOMBSTONE);
    WT_RET(__wt_upd_alloc_tombstone(session, &tombstone, NULL));
    if (btree->type == BTREE_COL_VAR)
        ret =
          __wt_col_modify(cbt, cbt->iface.recno, NULL, &tombstone, WT_UPDATE_INVALID, false, false);
    else
        ret =
          __wt_row_modify(cbt, &cbt->iface.key, NULL, &tombstone, WT_UPDATE_INVALID, false, false);

    if (ret != 0)
        __wt_free(session, tombstone);
    return (ret);
}

/*
 * __cursor_restart --
 *     Common cursor restart handling.
 */
static void
__cursor_restart(WT_SESSION_IMPL *session, uint64_t *yield_count, uint64_t *sleep_usecs)
{
    __wt_spin_backoff(yield_count, sleep_usecs);
    WT_STAT_CONN_DSRC_INCR(session, cursor_restart);
}

/*
 * __wt_btcur_reset --
 *     Invalidate the cursor position.
 */
int
__wt_btcur_reset(WT_CURSOR_BTREE *cbt)
{
    WT_CURSOR *cursor;
    WT_SESSION_IMPL *session;

    cursor = &cbt->iface;
    session = CUR2S(cbt);

    WT_STAT_CONN_DSRC_INCR(session, cursor_reset);

    F_CLR(cursor, WT_CURSTD_KEY_SET | WT_CURSTD_VALUE_SET);
    /* Initialize the update value as we are not pointing to any value. */
    cbt->upd_value->type = WT_UPDATE_INVALID;
    WT_TIME_WINDOW_INIT(&cbt->upd_value->tw);

    return (__cursor_reset(cbt));
}

/*
 * __cursor_search_prepared_failed --
 *     Report what is known about a failed search for a prepared operation's key. The assertion that
 *     follows loses the process, so gather enough state to tell a key that genuinely went missing
 *     apart from a search that failed for an unrelated reason, such as a cache stall or a failed
 *     read of the page the key lives on. Best effort: never fail the caller.
 */
static void
__cursor_search_prepared_failed(WT_CURSOR_BTREE *cbt, int search_ret)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_ITEM(tmp);
    WT_ERROR_INFO *err_info;
    WT_EVICT *evict;
    WT_ITEM *key;
    WT_SESSION_IMPL *session;
    WT_TXN *txn;
    WT_TXN_GLOBAL *txn_global;
    WT_TXN_OP *op;
    WT_TXN_SHARED *txn_shared;
    uint32_t i, op_key_matches, op_tree_matches;
    char ts_string[4][WT_TS_INT_STRING_SIZE];
    const char *key_string;

    session = CUR2S(cbt);
    btree = CUR2BT(cbt);
    conn = S2C(session);
    cache = conn->cache;
    evict = conn->evict;
    err_info = &session->err_info;
    key = &cbt->iface.key;
    txn = session->txn;
    txn_global = &conn->txn_global;
    txn_shared = WT_SESSION_TXN_SHARED(session);
    op_key_matches = op_tree_matches = 0;
    key_string = "[unavailable]";

    if (btree->type == BTREE_ROW && __wt_scr_alloc(session, 0, &tmp) == 0)
        key_string = __wt_buf_set_printable(session, key->data, key->size, false, tmp);

    __wt_errx(session,
      "prepared resolution failed to position on a key: search returned %d (%s), table %s (id "
      "%" PRIu32 ", type %d), key %s, size %" WT_SIZET_FMT ", recno %" PRIu64,
      search_ret, __wt_session_strerror(&session->iface, search_ret), btree->dhandle->name,
      btree->id, (int)btree->type, key_string, key->size, cbt->iface.recno);

    /*
     * The last error carries the reason a cache stall or a conflict turned into a rollback, which
     * is what distinguishes a search failure that has nothing to do with the key's existence.
     */
    __wt_errx(session,
      "prepared resolution failure: last error %d, sub-level error %d, error message: %s",
      err_info->err, err_info->sub_level_err,
      err_info->err_msg == NULL ? "[none]" : err_info->err_msg);

    __wt_errx(session,
      "prepared resolution failure: shared txn id %" PRIu64 ", pinned id %" PRIu64
      ", isolation %d, txn flags %#" PRIx32 ", mod count %" PRIu32,
      __wt_atomic_load_uint64_v_relaxed(&txn_shared->id),
      __wt_atomic_load_uint64_v_relaxed(&txn_shared->pinned_id), (int)txn->isolation, txn->flags,
      txn->mod_count);

    __wt_errx(session,
      "prepared resolution failure: time point id %" PRIu64 ", prepared id %" PRIu64
      ", prepare ts %s, commit ts %s, durable ts %s, rollback ts %s, time point flags %#" PRIx8,
      txn->time_point.id, txn->time_point.prepared_id,
      __wt_timestamp_to_string(txn->time_point.prepare_timestamp, ts_string[0]),
      __wt_timestamp_to_string(txn->time_point.commit_timestamp, ts_string[1]),
      __wt_timestamp_to_string(txn->time_point.durable_timestamp, ts_string[2]),
      __wt_timestamp_to_string(txn->time_point.rollback_timestamp, ts_string[3]),
      txn->time_point.flags);

    /*
     * Whether the oldest id and the oldest timestamp have moved past this transaction bounds what
     * else could have decided its updates were no longer needed.
     */
    __wt_errx(session,
      "prepared resolution failure: global oldest id %" PRIu64 ", current id %" PRIu64
      ", oldest ts %s, pinned ts %s, stable ts %s, checkpoint %s",
      __wt_atomic_load_uint64_v_relaxed(&txn_global->oldest_id),
      __wt_atomic_load_uint64_v_relaxed(&txn_global->current),
      __wt_timestamp_to_string(txn_global->oldest_timestamp, ts_string[0]),
      __wt_timestamp_to_string(txn_global->pinned_timestamp, ts_string[1]),
      __wt_timestamp_to_string(txn_global->stable_timestamp, ts_string[2]),
      txn_global->checkpoint_running ? "running" : "idle");

    __wt_errx(session,
      "prepared resolution failure: cache wait %" PRIu64 "us, session cache max wait %" PRIu64
      "us, connection cache max wait %" PRIu64 "us, eviction stuck %s, cache bytes in use %" PRIu64
      " of %" PRIu64 ", dirty bytes %" PRIu64,
      session->cache_wait_us, session->cache_max_wait_us, evict->cache_max_wait_us,
      __wt_evict_cache_stuck(session) ? "yes" : "no", __wt_cache_bytes_inuse(cache),
      conn->cache_size, __wt_cache_dirty_inuse(cache));

    /*
     * Count the operations in the modify list that target this key: more than one means the key is
     * being resolved twice, which the repeated key flag set at prepare is supposed to prevent.
     */
    for (i = 0, op = txn->mod; i < txn->mod_count; i++, op++) {
        if (op->btree != btree)
            continue;
        ++op_tree_matches;

        if (op->type == WT_TXN_OP_BASIC_ROW || op->type == WT_TXN_OP_INMEM_ROW) {
            /* Only compare keys we can compare: a collated compare needs a session pointer. */
            if (btree->collator != NULL || __wt_lex_compare(&op->u.op_row.key, key) != 0)
                continue;
        } else if (op->type == WT_TXN_OP_BASIC_COL || op->type == WT_TXN_OP_INMEM_COL) {
            if (op->u.op_col.recno != cbt->iface.recno)
                continue;
        } else
            continue;

        ++op_key_matches;
        __wt_errx(session,
          "prepared resolution failure: operation %" PRIu32
          " targets this key, type %d, flags "
          "%#" PRIx32 ", repeated key %s, update %s",
          i, (int)op->type, op->flags, F_ISSET(op, WT_TXN_OP_KEY_REPEATED) ? "yes" : "no",
          op->u.op_upd == NULL ? "cleared" : "set");
    }
    __wt_errx(session,
      "prepared resolution failure: %" PRIu32 " operations target this key, %" PRIu32
      " target this table",
      op_key_matches, op_tree_matches);

    __wt_scr_free(session, &tmp);
}

/*
 * __wt_btcur_search_prepared --
 *     Search and return exact matching records only.
 */
int
__wt_btcur_search_prepared(WT_CURSOR *cursor, WT_UPDATE **updp)
{
    WT_BTREE *btree;
    WT_CURSOR_BTREE *cbt;
    WT_DECL_RET;
    WT_UPDATE *upd;

    *updp = upd = NULL; /* -Wuninitialized */
    cbt = (WT_CURSOR_BTREE *)cursor;
    btree = CUR2BT(cbt);

    /*
     * Set the key only flag to indicate to the search that we don't want to check visibility we
     * just want to position on a key. This short circuits validity checking.
     */
    F_SET(&cbt->iface, WT_CURSTD_KEY_ONLY);
    /*
     * The search logic searches the pinned page first, which would be the previously resolved
     * update chain's page. If that doesn't find the key we want it searches from the root.
     */
    ret = __wt_btcur_search(cbt);
    F_CLR(&cbt->iface, WT_CURSTD_KEY_ONLY);
    /*
     * The following assertion relies on the fact that for every prepared update there must be an
     * associated key and we only resolve the same key once. The search can also fail for reasons
     * unrelated to the key's existence, so report the state that tells the two apart.
     */
    if (ret != 0)
        __cursor_search_prepared_failed(cbt, ret);
    WT_ASSERT_ALWAYS(CUR2S(cursor), ret == 0,
      "A valid key must exist when resolving prepared updates, search returned %d", ret);
    /* Get any uncommitted update from the in-memory page. */
    switch (btree->type) {
    case BTREE_ROW:
        /*
         * Any update must be either in the insert list, in which case search will have returned a
         * pointer for us, or as an update in a particular key's update list, in which case the slot
         * will be returned to us. In either case, we want the most recent update (any update
         * attempted after the prepare would have failed).
         */
        if (cbt->ins != NULL)
            upd = cbt->ins->upd;
        else if (cbt->ref->page->modify != NULL && cbt->ref->page->modify->mod_row_update != NULL)
            upd = cbt->ref->page->modify->mod_row_update[cbt->slot];
        break;
    case BTREE_COL_VAR:
        /*
         * Any update must be in the insert list and we want the most recent update (any update
         * attempted after the prepare would have failed).
         */
        if (cbt->ins != NULL)
            upd = cbt->ins->upd;

        break;
    }

    *updp = upd;
    return (0);
}

/*
 * __cursor_reposition_timing_stress --
 *     Optionally reposition the cursor 10% of times
 */
static WT_INLINE bool
__cursor_reposition_timing_stress(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;

    conn = S2C(session);

    if (FLD_ISSET(conn->timing_stress_flags, WT_TIMING_STRESS_EVICT_REPOSITION) &&
      __wt_random(&session->rnd_random) % 10 == 0)
        return (true);

    return (false);
}

/*
 * __wti_btcur_evict_reposition --
 *     Try to evict the page and reposition the cursor on the saved key.
 */
int
__wti_btcur_evict_reposition(WT_CURSOR_BTREE *cbt)
{
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;

    cursor = &cbt->iface;
    session = CUR2S(cbt);

    /* It's not always OK to release the cursor position */
    if (!F_ISSET(cursor, WT_CURSTD_EVICT_REPOSITION))
        return (0);

    /*
     * Try to evict the page and then reposition the cursor back to the page for operations with
     * snapshot isolation and for pages that require urgent eviction. Snapshot isolation level
     * maintains a snapshot allowing the cursor to point at the correct value after a reposition
     * unlike read committed isolation level.
     */
    if (session->txn->isolation == WT_ISO_SNAPSHOT && F_ISSET(session->txn, WT_TXN_RUNNING) &&
      (__wt_evict_page_soon_check(session, cbt->ref, NULL) ||
        __cursor_reposition_timing_stress(session))) {

        WT_STAT_CONN_DSRC_INCR(session, cursor_reposition);
        WT_ERR(__wt_cursor_localkey(cursor));
        WT_ERR(__cursor_reset(cbt));
        WT_WITHOUT_EVICT_REPOSITION(ret = __wt_btcur_search(cbt));
        WT_ERR(ret);
    }

err:
    if (ret != 0) {
        WT_STAT_CONN_DSRC_INCR(session, cursor_reposition_failed);
        /*
         * If we got a WT_ROLLBACK it is because there is a lot of cache pressure and the
         * transaction is being killed - don't panic in that case.
         */
        if (ret != WT_ROLLBACK)
            WT_RET_PANIC(session, ret, "failed to reposition the cursor");
    }

    return (ret);
}

/*
 * __wt_btcur_search --
 *     Search for a matching record in the tree.
 */
int
__wt_btcur_search(WT_CURSOR_BTREE *cbt)
{
    WT_CURFILE_STATE state;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    bool key_out_of_bounds, leaf_found, valid;

    cursor = &cbt->iface;
    key_out_of_bounds = false;
    session = CUR2S(cbt);
    valid = false;

    WT_STAT_CONN_DSRC_INCR(session, cursor_search);

    WT_RET(__wt_txn_search_check(session));
    __cursor_state_save(cursor, &state);

    /*
     * The pinned page goes away if we search the tree, get a local copy of any pinned key and
     * discard any pinned value, then re-save the cursor state. Done before searching pinned pages
     * (unlike other cursor functions), because we don't anticipate applications searching for a key
     * they currently have pinned.)
     */
    WT_ERR(__wt_cursor_localkey(cursor));
    __cursor_novalue(cursor);
    __cursor_state_save(cursor, &state);

    /*
     * Check that the provided search key is within bounds. If not, return WT_NOTFOUND and early
     * exit.
     */
    WT_ERR(__btcur_bounds_contains_key(
      session, cursor, &cursor->key, cursor->recno, &key_out_of_bounds, NULL));
    if (key_out_of_bounds) {
        WT_STAT_CONN_DSRC_INCR(session, cursor_bounds_search_early_exit);
        WT_ERR(WT_NOTFOUND);
    }

    /*
     * If we have a page pinned, search it; if we don't have a page pinned, or the search of the
     * pinned page doesn't find an exact match, search from the root.
     */
    if (__cursor_page_pinned(cbt, true)) {
        __wt_txn_cursor_op(session);

        WT_ERR(__cursor_search(cbt, cbt->ref, &leaf_found, false));
        if (leaf_found && cbt->compare == 0)
            WT_ERR(__wti_cursor_valid(cbt, &valid, false));
    }
    if (!valid) {
        WT_ERR(__wt_cursor_func_init(cbt, true));

        WT_ERR(__cursor_search(cbt, NULL, NULL, false));
        if (cbt->compare == 0)
            WT_ERR(__wti_cursor_valid(cbt, &valid, false));
    }

    if (valid)
        ret = F_ISSET(cursor, WT_CURSTD_KEY_ONLY) ? __wt_key_return(cbt) :
                                                    __cursor_kv_return(cbt, cbt->upd_value);
    else
        ret = WT_NOTFOUND;

    /*
     * The format test program does repeatable reads testing, and wants to dump the cursor page on
     * failure. It sets up a callback for that purpose, and we pay a cache miss per search to make
     * that work.
     */
    if (session->format_private != NULL)
        session->format_private(cursor, ret, session->format_private_arg);

#ifdef HAVE_DIAGNOSTIC
    if (ret == 0)
        WT_ERR(__wt_cursor_key_order_init(cbt));
#endif

    if (ret == 0)
        WT_ERR(__wti_btcur_evict_reposition(cbt));

err:
    if (ret != 0) {
        WT_TRET(__cursor_reset(cbt));
        __cursor_state_restore(cursor, &state);
    }
    return (ret);
}

/*
 * __btcur_search_neighboring --
 *     Search for a valid record around the cursor location.
 *
 */
static int
__btcur_search_neighboring(WT_CURSOR_BTREE *cbt, WT_CURFILE_STATE *state, int *exact)
{
    WT_BTREE *btree;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;

    btree = CUR2BT(cbt);
    cursor = &cbt->iface;
    session = CUR2S(cbt);

    /*
     * We didn't find an exact match: try after the search key, then before. We have to loop here
     * because at low isolation levels, new records could appear as we are stepping through the
     * tree.
     */
    while ((ret = __wt_btcur_next(cbt, false)) != WT_NOTFOUND) {
        WT_RET(ret);
        if (btree->type == BTREE_ROW)
            WT_RET(__wt_compare(session, btree->collator, &cursor->key, &state->key, exact));
        else
            *exact = cbt->recno < state->recno ? -1 : cbt->recno == state->recno ? 0 : 1;
        if (*exact >= 0)
            return (ret);
    }

    /*
     * We walked to the end of the tree without finding a match. Walk backwards instead.
     */
    while ((ret = __wt_btcur_prev(cbt, false)) != WT_NOTFOUND) {
        WT_RET(ret);
        if (btree->type == BTREE_ROW)
            WT_RET(__wt_compare(session, btree->collator, &cursor->key, &state->key, exact));
        else
            *exact = cbt->recno < state->recno ? -1 : cbt->recno == state->recno ? 0 : 1;
        if (*exact <= 0)
            return (ret);
    }
    return (ret);
}

/*
 * __btcur_search_near_row_pinned_page --
 *     Search a row store pinned page before searching from the root in search near.
 */
static WT_INLINE int
__btcur_search_near_row_pinned_page(WT_CURSOR_BTREE *cbt, bool *validp)
{
    WT_SESSION_IMPL *session;
    bool leaf_found;

    leaf_found = false;
    session = CUR2S(cbt);

    /* We only do this search for row-store. */
    if (CUR2BT(cbt)->type != BTREE_ROW || !__cursor_page_pinned(cbt, true))
        return (0);

    /* If we have a row-store page pinned, search it. */
    __wt_txn_cursor_op(session);

    /*
     * Set the "insert" flag for row-store search; we may intend to position the cursor at the end
     * of the tree, rather than match an existing record.
     */
    WT_RET(__cursor_row_search(cbt, true, cbt->ref, &leaf_found));

    /*
     * Only use the pinned page search results if search returns an exact match or a slot other than
     * the page's boundary slots, if that's not the case, a neighbor page might offer a better
     * match. This test is simplistic as we're ignoring append lists (there may be no page slots or
     * we might be legitimately positioned after the last page slot). Ignore those cases, it makes
     * things too complicated.
     *
     * If there's an exact match, the row-store search function built the key in the cursor's
     * temporary buffer.
     */
    if (leaf_found &&
      (cbt->compare == 0 || (cbt->slot != 0 && cbt->slot != cbt->ref->page->entries - 1)))
        WT_RET(__wti_cursor_valid(cbt, validp, true));

    return (0);
}

/*
 * __wt_btcur_search_near --
 *     Search for a record in the tree.
 */
int
__wt_btcur_search_near(WT_CURSOR_BTREE *cbt, int *exactp)
{
    WT_CURFILE_STATE state;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    int bounds_reposition_exact, exact;
    bool valid;

    bounds_reposition_exact = exact = 0;
    cursor = &cbt->iface;
    session = CUR2S(cbt);
    valid = false;

    WT_STAT_CONN_DSRC_INCR(session, cursor_search_near);

    WT_RET(__wt_txn_search_check(session));
    __cursor_state_save(cursor, &state);

    /*
     * The pinned page goes away if we search the tree, get a local copy of any pinned key and
     * discard any pinned value, then re-save the cursor state. Done before searching pinned pages
     * (unlike other cursor functions), because we don't anticipate applications searching for a key
     * they currently have pinned.)
     */
    WT_ERR(__wt_cursor_localkey(cursor));
    __cursor_novalue(cursor);
    __cursor_state_save(cursor, &state);

    /*
     * If the given cursor has bounds set we should search from those bounds. This is required when
     * the search key is outside the bounds. Otherwise search near should behave as normal with an
     * additional bounds check after the call to row/col search.
     */
    if (WT_CURSOR_BOUNDS_SET(cursor))
        WT_ERR(__btcur_bounds_search_near_reposition(session, cbt, &bounds_reposition_exact));

    /*
     * For row-store search the pinned page if there is one. Unlike WT_CURSOR.search, ignore pinned
     * pages in the case of column-store, search-near isn't an interesting enough case for
     * column-store to add the complexity needed to avoid the tree search.
     */
    WT_ERR(__btcur_search_near_row_pinned_page(cbt, &valid));

    /* The general case is that valid is false here as we didn't have a pinned page. */
    if (!valid) {
        WT_ERR(__wt_cursor_func_init(cbt, true));

        /*
         * Set the "insert" flag for row-store search; we may intend to position the cursor at the
         * the end of the tree, rather than match an existing record. (LSM requires this semantic.)
         */
        WT_ERR(__cursor_search(cbt, NULL, NULL, true));
        WT_ERR(__wti_cursor_valid(cbt, &valid, true));
    }

    /*
     * If we find a valid key return the record.
     *
     * Else, move to the next key in the tree (bias for prefix searches). Cursor next skips invalid
     * rows, so we don't have to test for them again.
     *
     * Else, redo the search and move to the previous key in the tree. Cursor previous skips invalid
     * rows, so we don't have to test for them again.
     *
     * If that fails, quit, there's no record to return.
     */
    if (valid) {
        /* If the bounded cursor logic repositioned the cursor override exact. */
        exact = bounds_reposition_exact != 0 ? bounds_reposition_exact : cbt->compare;
        WT_ERR(__cursor_kv_return(cbt, cbt->upd_value));
    } else {
        /* We didn't find an exact match, try to find the nearest one. */
        WT_WITHOUT_EVICT_REPOSITION(ret = __btcur_search_neighboring(cbt, &state, &exact));
        WT_ERR(ret);
    }

    if (ret == 0)
        WT_ERR(__wti_btcur_evict_reposition(cbt));
err:
    if (ret == 0 && exactp != NULL)
        *exactp = exact;

#ifdef HAVE_DIAGNOSTIC
    if (ret == 0)
        WT_TRET(__wt_cursor_key_order_init(cbt));
#endif

    if (ret != 0) {
        /*
         * It is important that this reset is kept as the cursor state is modified in the above prev
         * and next loops. Those internally do reset the cursor but not when performing a prefix
         * search near.
         */
        WT_TRET(__cursor_reset(cbt));
        __cursor_state_restore(cursor, &state);
    }
    return (ret);
}

/*
 * __btcur_seek_retain --
 *     Keep the cursor on the blocked record a seek landed on, so a retry re-reads it. Only
 *     iteration normally records how to re-read a record.
 */
static int
__btcur_seek_retain(WT_CURSOR_BTREE *cbt, bool next)
{
    __wti_btcur_iterate_setup(cbt);
    cbt->iter_retry = cbt->ins != NULL ? WT_CBT_RETRY_INSERT : WT_CBT_RETRY_PAGE;
    F_SET(cbt, next ? WT_CBT_ITERATE_RETRY_NEXT : WT_CBT_ITERATE_RETRY_PREV);

    /* Expose the blocked key, as iteration does on a conflict. */
    WT_RET(__wt_key_return(cbt));
    F_CLR(&cbt->iface, WT_CURSTD_KEY_SET);
    return (0);
}

/*
 * __btcur_seek_requested_side --
 *     Return whether a record that compares to the seek key as given is on the requested side.
 */
static WT_INLINE bool
__btcur_seek_requested_side(int cmp, bool next, bool inclusive)
{
    return ((cmp == 0 && inclusive) || (next && cmp > 0) || (!next && cmp < 0));
}

/*
 * __btcur_seek --
 *     Search for the seek key, then read the landed record or step from it.
 */
static int
__btcur_seek(WT_CURSOR_BTREE *cbt, bool next, bool inclusive)
{
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    bool key_out_of_bounds, upper, valid;

    cursor = &cbt->iface;
    session = CUR2S(cbt);
    key_out_of_bounds = upper = valid = false;

    WT_ASSERT(session, CUR2BT(cbt)->type == BTREE_ROW);

    WT_RET(__wt_txn_search_check(session));

    /* The reset releases the pinned page, so copy a key that points into it. */
    WT_ERR(__wt_cursor_localkey(cursor));
    __cursor_novalue(cursor);
    WT_ERR(__wt_cursor_func_init(cbt, true));

    /* Stepping only checks the bound ahead of it, so a key outside the bounds would escape them. */
    WT_ERR(__btcur_bounds_contains_key(
      session, cursor, &cursor->key, WT_RECNO_OOB, &key_out_of_bounds, &upper));
    WT_ERR_ASSERT(session, WT_DIAGNOSTIC_CURSOR_CHECK, !key_out_of_bounds, EINVAL,
      "Seek key is outside the cursor's bounds");

    WT_ERR(__cursor_row_search(cbt, false, NULL, NULL));
    F_CLR(cursor, WT_CURSTD_KEY_SET);

    /* Read the landed record only if it is on the requested side of the key. */
    if (__btcur_seek_requested_side(cbt->compare, next, inclusive)) {
        ret = __wti_cursor_valid(cbt, &valid, true);
        if (ret == WT_PREPARE_CONFLICT) {
            WT_ERR(__btcur_seek_retain(cbt, next));
            return (WT_PREPARE_CONFLICT);
        }
        WT_ERR(ret);
    }

    if (valid) {
        WT_ERR(__wt_key_return(cbt));
        __wt_value_return(cbt, cbt->upd_value);
#ifdef HAVE_DIAGNOSTIC
        WT_ERR(__wt_cursor_key_order_init(cbt));
#endif
        return (0);
    }

    /*
     * The landed record is excluded or not visible, so step from it. A prepare conflict while
     * stepping leaves the cursor on the blocked record, so no retry setup is needed here.
     */
    return (next ? __wt_btcur_next(cbt, false) : __wt_btcur_prev(cbt, false));

err:
    WT_TRET(__cursor_reset(cbt));
    return (ret);
}

/*
 * __wt_btcur_seek --
 *     Position a row-store cursor on the first visible record within the cursor's bounds at or past
 *     the cursor's key in a direction, never reading records on the other side. The key must be
 *     within the bounds. On a prepare conflict the cursor stays on the blocked record.
 */
int
__wt_btcur_seek(WT_CURSOR_BTREE *cbt, bool next, bool inclusive)
{
    WT_CURSOR *cursor;
    WT_DECL_ITEM(seek_key);
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    int cmp, pass_ret;

    cursor = &cbt->iface;
    session = CUR2S(cbt);

    if (session->txn->isolation != WT_ISO_READ_UNCOMMITTED)
        return (__btcur_seek(cbt, next, inclusive));

    /*
     * With read-uncommitted isolation, a concurrent insert between the search and the step can be
     * visible on the other side of the key. Search again: the search lands on the insert or beyond
     * it, and the step moves past it without reading it.
     */
    WT_RET(__wt_scr_alloc(session, cursor->key.size, &seek_key));
    WT_ERR(__wt_buf_set(session, seek_key, cursor->key.data, cursor->key.size));
    for (;;) {
        /* Keep the pass result apart from ret, which the calls below overwrite. */
        pass_ret = __btcur_seek(cbt, next, inclusive);
        if (pass_ret != 0 && pass_ret != WT_PREPARE_CONFLICT)
            break;
        WT_ERR(__wt_compare(session, CUR2BT(cbt)->collator, &cursor->key, seek_key, &cmp));
        if (__btcur_seek_requested_side(cmp, next, inclusive))
            break;
        F_CLR(cursor, WT_CURSTD_KEY_SET);
        WT_ERR(__wt_buf_set(session, &cursor->key, seek_key->data, seek_key->size));
        F_SET(cursor, WT_CURSTD_KEY_EXT);
    }
    ret = pass_ret;

    if (0) {
err:
        WT_TRET(__cursor_reset(cbt));
    }
    __wt_scr_free(session, &seek_key);
    return (ret);
}

/*
 * __wt_btcur_insert --
 *     Insert a record into the tree.
 */
int
__wt_btcur_insert(WT_CURSOR_BTREE *cbt)
{
    WT_BTREE *btree;
    WT_CURFILE_STATE state;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    size_t insert_bytes;
    uint64_t sleep_usecs, yield_count;
    bool append_key, key_out_of_bounds, valid;

    btree = CUR2BT(cbt);
    cursor = &cbt->iface;
    insert_bytes = cursor->key.size + cursor->value.size;
    session = CUR2S(cbt);
    yield_count = sleep_usecs = 0;

    WT_STAT_CONN_DSRC_INCR(session, cursor_insert);
    WT_STAT_CONN_DSRC_INCRV(session, cursor_insert_bytes, insert_bytes);

    if (btree->type == BTREE_ROW)
        WT_RET(__cursor_size_chk(session, &cursor->key));
    WT_RET(__cursor_size_chk(session, &cursor->value));
    WT_RET(__cursor_disagg_size_chk(session, &cursor->key, &cursor->value));

    /* It's no longer possible to bulk-load into the tree. */
    __wt_btree_disable_bulk(session);

    /*
     * Insert a new record if WT_CURSTD_APPEND configured, (ignoring any application set record
     * number). Although append can't be configured for a row-store, this code would break if it
     * were, and that's owned by the upper cursor layer, be cautious.
     */
    append_key = F_ISSET(cursor, WT_CURSTD_APPEND) && btree->type != BTREE_ROW;

    /* Save the cursor state. */
    __cursor_state_save(cursor, &state);

    /*
     * Check that the provided insert key is within bounds. If not, return WT_NOTFOUND and early
     * exit.
     */
    WT_ERR(__btcur_bounds_contains_key(
      session, cursor, &cursor->key, cursor->recno, &key_out_of_bounds, NULL));
    if (key_out_of_bounds)
        WT_ERR(WT_NOTFOUND);

    /*
     * If inserting with overwrite configured, and positioned to an on-page key, the update doesn't
     * require another search. Cursors configured for append aren't included, regardless of whether
     * or not they meet all other criteria.
     */
    if (__cursor_page_pinned(cbt, false) && F_ISSET(cursor, WT_CURSTD_OVERWRITE) && !append_key) {
        WT_ERR(__wt_txn_autocommit_check(session));
        /*
         * The cursor position may not be exact (the cursor's comparison value not equal to zero).
         * Correct to an exact match so we can update whatever we're pointing at.
         */
        cbt->compare = 0;
        ret = __cursor_modify(cbt, &cbt->iface.value, WT_UPDATE_STANDARD);
        if (ret == 0)
            goto done;

        /*
         * The pinned page goes away if we fail for any reason, get a local copy of any pinned key
         * or value. (Restart could still use the pinned page, but that's an unlikely path.) Re-save
         * the cursor state: we may retry but eventually fail.
         */
        WT_TRET(__wt_cursor_localkey(cursor));
        WT_TRET(__cursor_localvalue(cursor));
        __cursor_state_save(cursor, &state);
        goto err;
    }

    /*
     * The pinned page goes away if we do a search, get a local copy of any pinned key or value.
     * Re-save the cursor state: we may retry but eventually fail.
     */
    WT_ERR(__wt_cursor_localkey(cursor));
    WT_ERR(__cursor_localvalue(cursor));
    __cursor_state_save(cursor, &state);

retry:
    WT_ERR(__wt_cursor_func_init(cbt, true));
    /* append_key can only be true for column-store. */
    if (append_key) {
        /*
         * Optionally insert a new record (ignoring the application's record number). The real
         * record number is allocated by the serialized append operation.
         */
        cbt->iface.recno = WT_RECNO_OOB;
        cbt->compare = 1;
        WT_ERR(__cursor_col_search(cbt, NULL, NULL));
        WT_ERR(__cursor_modify(cbt, &cbt->iface.value, WT_UPDATE_STANDARD));
        cursor->recno = cbt->recno;
    } else {
        WT_ERR(__cursor_search(cbt, NULL, NULL, true));

        /* If not overwriting, fail if the key exists, else insert the key/value pair. */
        if (!F_ISSET(cursor, WT_CURSTD_OVERWRITE) && cbt->compare == 0) {
            WT_ERR(__wti_cursor_valid(cbt, &valid, false));
            if (valid)
                goto duplicate;
        }

        WT_ERR(__cursor_modify(cbt, &cbt->iface.value, WT_UPDATE_STANDARD));
    }

err:
    if (ret == WT_RESTART) {
        __cursor_restart(session, &yield_count, &sleep_usecs);
        goto retry;
    }

    /* Return the found value for any duplicate key. */
    if (0) {
duplicate:
        if (F_ISSET(cursor, WT_CURSTD_DUP_NO_VALUE))
            ret = WT_DUPLICATE_KEY;
        else {
            __wt_value_return(cbt, cbt->upd_value);
            if ((ret = __cursor_localvalue(cursor)) == 0)
                ret = WT_DUPLICATE_KEY;
        }
    }

    /* Insert doesn't maintain a position across calls, clear resources. */
    if (ret == 0) {
done:
        F_CLR(cursor, WT_CURSTD_KEY_SET | WT_CURSTD_VALUE_SET);
        if (append_key)
            F_SET(cursor, WT_CURSTD_KEY_EXT);
    }
    WT_TRET(__cursor_reset(cbt));
    if (ret != 0 && ret != WT_DUPLICATE_KEY)
        __cursor_state_restore(cursor, &state);

    return (ret);
}

/*
 * __curfile_update_check --
 *     Check whether an update would conflict. This function expects the cursor to already be
 *     positioned. It should be called before deciding whether to skip an update operation based on
 *     existence of a visible update for a key --
 *     even if there is no value visible to the transaction, an update could still conflict.
 */
static int
__curfile_update_check(WT_CURSOR_BTREE *cbt)
{
    WT_BTREE *btree;
    WT_PAGE *page;
    WT_SESSION_IMPL *session;
    WT_UPDATE *upd;

    btree = CUR2BT(cbt);
    page = cbt->ref->page;
    session = CUR2S(cbt);
    upd = NULL;

    if (cbt->compare != 0)
        return (0);

    if (cbt->ins != NULL)
        upd = cbt->ins->upd;
    else if (btree->type == BTREE_ROW && page->modify != NULL &&
      page->modify->mod_row_update != NULL)
        upd = page->modify->mod_row_update[cbt->slot];

    return (__wt_txn_modify_check(session, cbt, upd, NULL, WT_UPDATE_STANDARD));
}

/*
 * __wt_btcur_remove --
 *     Remove a record from the tree.
 */
int
__wt_btcur_remove(WT_CURSOR_BTREE *cbt, bool positioned)
{
    WT_CURFILE_STATE state;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    uint64_t sleep_usecs, yield_count;
    bool searched, valid;

    cursor = &cbt->iface;
    session = CUR2S(cbt);
    yield_count = sleep_usecs = 0;
    searched = false;

    WT_STAT_CONN_DSRC_INCR(session, cursor_remove);
    WT_STAT_CONN_DSRC_INCRV(session, cursor_remove_bytes, cursor->key.size);

    /* Save the cursor state. */
    __cursor_state_save(cursor, &state);

    /*
     * If remove is positioned to an on-page key, the remove doesn't require another search. There's
     * trickiness in the page-pinned check. By definition a remove operation leaves a cursor
     * positioned if it's initially positioned. However, if every item on the page is deleted and we
     * unpin the page, eviction might delete the page and our search will re-instantiate an empty
     * page for us. Cursor remove returns not-found whether or not that eviction/deletion happens,
     * and in that case, we'll fail when we try to point the cursor at the key on the page to
     * satisfy the positioned requirement. It's arguably safe to simply leave the key initialized in
     * the cursor (as that's all a positioned cursor implies), but it's probably safer to avoid page
     * eviction entirely in the positioned case.
     */
    if (__cursor_page_pinned(cbt, false)) {
        WT_ERR(__wt_txn_autocommit_check(session));

        /*
         * The cursor position may not be exact (the cursor's comparison value not equal to zero).
         * Correct to an exact match so we can remove whatever we're pointing at.
         */
        cbt->compare = 0;
        ret = __cursor_modify(cbt, NULL, WT_UPDATE_TOMBSTONE);
        if (ret == 0)
            goto done;
        goto err;
    }

retry:
    /*
     * Note these steps must be repeatable, we'll continue to take this path as long as we encounter
     * WT_RESTART.
     *
     * Any pinned page goes away if we do a search, including as a result of a restart. Get a local
     * copy of any pinned key and re-save the cursor state: we may retry but eventually fail.
     */
    WT_ERR(__wt_cursor_localkey(cursor));
    __cursor_state_save(cursor, &state);
    searched = true;

    WT_ERR(__wt_cursor_func_init(cbt, true));
    WT_ERR(__cursor_search(cbt, NULL, NULL, false));
    if (cbt->compare == 0) {
        /*
         * If we find a matching record, check whether an update would conflict. Do this before
         * checking if the update is visible in __wti_cursor_valid, or we can miss conflicts.
         */
        WT_ERR(__curfile_update_check(cbt));
        WT_WITH_UPDATE_VALUE_SKIP_BUF(ret = __wti_cursor_valid(cbt, &valid, true));
        WT_ERR(ret);
        if (!valid)
            WT_ERR(WT_NOTFOUND);

        ret = __cursor_modify(cbt, NULL, WT_UPDATE_TOMBSTONE);
    } else
        WT_ERR(WT_NOTFOUND);

err:
    if (ret == WT_RESTART) {
        __cursor_restart(session, &yield_count, &sleep_usecs);
        goto retry;
    }

    if (ret == 0) {
        /*
         * If positioned originally, but we had to do a search, acquire a position so we can return
         * success.
         *
         * If not positioned originally, leave it that way, clear any key and reset the cursor.
         */
        if (positioned) {
            if (searched)
                WT_TRET(__wt_key_return(cbt));
        } else {
            F_CLR(cursor, WT_CURSTD_KEY_SET);
            WT_TRET(__cursor_reset(cbt));
        }

        /*
         * Check the return status again as we might have encountered an error setting the return
         * key or resetting the cursor after an otherwise successful remove.
         */
        if (ret != 0) {
            WT_TRET(__cursor_reset(cbt));
            __cursor_state_restore(cursor, &state);
        }
    } else {
        /*
         * Reset the cursor and restore the original cursor key: done after clearing the return
         * value in the clause immediately above so we don't lose an error value if cursor reset
         * fails.
         */
        WT_TRET(__cursor_reset(cbt));
        __cursor_state_restore(cursor, &state);
    }

done:
    /*
     * Upper level cursor removes don't expect the cursor value to be set after a successful remove
     * (and check in diagnostic mode). Error handling may have converted failure to a success, do a
     * final check.
     */
    if (ret == 0)
        F_CLR(cursor, WT_CURSTD_VALUE_SET);

    return (ret);
}

/*
 * __btcur_update --
 *     Update a record in the tree.
 */
static int
__btcur_update(WT_CURSOR_BTREE *cbt, WT_ITEM *value, u_int modify_type)
{
    WT_CURFILE_STATE state;
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    uint64_t sleep_usecs, yield_count;
    bool key_out_of_bounds, valid;

    cursor = &cbt->iface;
    session = CUR2S(cbt);
    yield_count = sleep_usecs = 0;

    /* It's no longer possible to bulk-load into the tree. */
    __wt_btree_disable_bulk(session);

    /* Save the cursor state. */
    __cursor_state_save(cursor, &state);

    /*
     * Check that the provided update key is within bounds. If not, return WT_NOTFOUND and early
     * exit.
     */
    WT_ERR(__btcur_bounds_contains_key(
      session, cursor, &cursor->key, cursor->recno, &key_out_of_bounds, NULL));
    if (key_out_of_bounds)
        WT_ERR(WT_NOTFOUND);

    /*
     * If update positioned to an on-page key, the update doesn't require another search. We don't
     * care about the "overwrite" configuration because regardless of the overwrite setting, any
     * existing record is updated, and the record must exist with a positioned cursor.
     */
    if (__cursor_page_pinned(cbt, false)) {
        WT_ERR(__wt_txn_autocommit_check(session));

        /*
         * The cursor position may not be exact (the cursor's comparison value not equal to zero).
         * Correct to an exact match so we can update whatever we're pointing at.
         */
        cbt->compare = 0;
        ret = __cursor_modify(cbt, value, modify_type);
        if (ret == 0)
            goto done;

        /*
         * The pinned page goes away if we fail for any reason, get a local copy of any pinned key
         * or value. (Restart could still use the pinned page, but that's an unlikely path.) Re-save
         * the cursor state: we may retry but eventually fail.
         */
        WT_TRET(__wt_cursor_localkey(cursor));
        WT_TRET(__cursor_localvalue(cursor));
        __cursor_state_save(cursor, &state);
        goto err;
    }

    /*
     * The pinned page goes away if we do a search, get a local copy of any pinned key or value.
     * Re-save the cursor state: we may retry but eventually fail.
     */
    WT_ERR(__wt_cursor_localkey(cursor));
    WT_ERR(__cursor_localvalue(cursor));
    __cursor_state_save(cursor, &state);

retry:
    WT_ERR(__wt_cursor_func_init(cbt, true));
    WT_ERR(__cursor_search(cbt, NULL, NULL, true));
    /*
     * If not overwriting, fail if the key does not exist. If we find a matching record, check
     * whether an update would conflict. Do this before checking if the update is visible in
     * __wti_cursor_valid, or we can miss conflicts.
     */
    if (!F_ISSET(cursor, WT_CURSTD_OVERWRITE)) {
        WT_ERR(__curfile_update_check(cbt));
        if (cbt->compare == 0) {
            WT_WITH_UPDATE_VALUE_SKIP_BUF(ret = __wti_cursor_valid(cbt, &valid, false));
            WT_ERR(ret);
            if (!valid)
                WT_ERR(WT_NOTFOUND);
        } else
            WT_ERR(WT_NOTFOUND);
    }
    ret = __cursor_modify(cbt, value, modify_type);

err:
    if (ret == WT_RESTART) {
        __cursor_restart(session, &yield_count, &sleep_usecs);
        goto retry;
    }

    /*
     * If successful, point the cursor at internal copies of the data. We could shuffle memory in
     * the cursor so the key/value pair are in local buffer memory, but that's a data copy. We don't
     * want to do another search (and we might get a different update structure if we race). To make
     * this work, we add a field to the btree cursor to pass back a pointer to the modify function's
     * allocated update structure.
     */
    if (ret == 0) {
done:
        switch (modify_type) {
        case WT_UPDATE_STANDARD:
            /*
             * WT_CURSOR.update returns a key and a value.
             */
            ret = __cursor_kv_return(cbt, cbt->modify_update);
            break;
        case WT_UPDATE_RESERVE:
            /*
             * WT_CURSOR.reserve doesn't return any value.
             */
            F_CLR(cursor, WT_CURSTD_VALUE_SET);
        /* FALLTHROUGH */
        case WT_UPDATE_MODIFY:
            /*
             * WT_CURSOR.modify has already created the return value and our job is to leave it
             * untouched.
             */
            ret = __wt_key_return(cbt);
            break;
        case WT_UPDATE_TOMBSTONE:
        default:
            return (__wt_illegal_value(session, modify_type));
        }
    }

    if (ret != 0) {
        WT_TRET(__cursor_reset(cbt));
        __cursor_state_restore(cursor, &state);
    }

    return (ret);
}

/*
 * __cursor_chain_needs_full_upd --
 *     Return if the update chain needs to have a full update (rather than a modify) placed at the
 *     head.
 */
static bool
__cursor_chain_needs_full_upd(WT_CURSOR_BTREE *cbt)
{
    WT_CURSOR *cursor;
    WT_PAGE *page;
    WT_SESSION_IMPL *session;
    WT_UPDATE *upd;
    size_t upd_size;
    int i;

    cursor = &cbt->iface;
    page = cbt->ref->page;
    session = CUR2S(cbt);

    upd = NULL;
    if (cbt->ins != NULL)
        upd = cbt->ins->upd;
    else if (CUR2BT(cbt)->type == BTREE_ROW && page->modify != NULL &&
      page->modify->mod_row_update != NULL)
        upd = page->modify->mod_row_update[cbt->slot];

    /*
     * Don't put a new update on top of an aborted update or non-aborted tombstone. Anything reading
     * the update chain cannot tell the difference between (1) an aborted set of updates from a
     * rolled-back transaction, and (2) an in-flight, uncommitted rollback.
     *
     * This becomes a problem when trying to construct full values from a sequence of modifies,
     * since the deltas are calculated using normal visibility rules - but if we can't disambiguate
     * those two cases, we can't know which transaction the aborted entries belong to, so we can't
     * calculate a correct delta. (This is only a problem in read-uncommitted isolation.)
     */
    if (upd != NULL &&
      (__wt_tsan_suppress_load_uint64_v(&upd->txnid) == WT_TXN_ABORTED ||
        upd->type == WT_UPDATE_TOMBSTONE))
        return (true);

    /*
     * Step through the modify operations at the beginning of the chain.
     *
     * Deleted or standard updates are anticipated to be sufficient to base the modify (although
     * that's not guaranteed: they may not be visible or might abort before we read them). Also,
     * this is not a hard limit, threads can race modifying updates.
     *
     * If the total size in bytes of the updates exceeds some factor of the underlying value size
     * (which we know because the cursor is positioned), create a new full copy of the value. This
     * limits the cache pressure from creating full copies to that factor: with the default factor
     * of 1, the total size in memory of a set of modify updates is limited to double the size of
     * the modifies.
     *
     * Otherwise, limit the length of the update chain to bound the cost of rebuilding the value
     * during reads. When history has to be maintained, creating extra copies of large documents
     * multiplies cache pressure because the old ones cannot be freed, so allow the modify chain to
     * grow.
     */
    for (i = 0, upd_size = 0; upd != NULL && upd->type == WT_UPDATE_MODIFY; ++i, upd = upd->next) {
        if (i >= WT_MODIFY_UPDATE_MAX)
            return (true);
        upd_size += WT_UPDATE_MEMSIZE(upd);
        if (i >= WT_MODIFY_UPDATE_MIN && upd_size * WT_MODIFY_MEM_FRACTION >= cursor->value.size)
            return (true);
    }
    if (i >= WT_MODIFY_UPDATE_MIN && upd != NULL && upd->type == WT_UPDATE_STANDARD &&
      __wt_txn_upd_visible_all(session, upd))
        return (true);
    return (false);
}

/*
 * __wt_btcur_modify --
 *     Modify a record in the tree.
 */
int
__wt_btcur_modify(WT_CURSOR_BTREE *cbt, WT_MODIFY *entries, int nentries)
{
    WT_CURFILE_STATE state;
    WT_CURSOR *cursor;
    WT_DECL_ITEM(modify);
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    size_t max_memsize, new, orig;
    uint64_t sleep_usecs, yield_count;
    bool key_out_of_bounds, leaf_found, overwrite, valid;

    cursor = &cbt->iface;
    session = CUR2S(cbt);
    yield_count = sleep_usecs = 0;

    /* Save the cursor state. */
    __cursor_state_save(cursor, &state);

    /*
     * Get the current value and apply the modification to it, for a few reasons: first, we set the
     * updated value so the application can retrieve the cursor's value; second, we use the updated
     * value as the update if the update chain is too long; third, there's a check if the updated
     * value is too large to store; fourth, to simplify the count of bytes being added/removed;
     * fifth, we can get into serious trouble if we attempt to modify a value that doesn't exist or
     * read a value that might not exist in the future. For the fifth reason, fail if in anything
     * other than a snapshot transaction, read-committed and read-uncommitted imply values that
     * might disappear out from under us or an inability to repeat point-in-time reads.
     *
     * Also, an application might read a value outside of a transaction and then call modify. For
     * that to work, the read must be part of the transaction that performs the update for
     * correctness, otherwise we could race with another thread and end up modifying the wrong
     * value. A clever application could get this right (imagine threads that only updated
     * non-overlapping, fixed-length byte strings), but it's unsafe because it will work most of the
     * time and the failure is unlikely to be detected. Require explicit transactions for modify
     * operations.
     */
    if (session->txn->isolation != WT_ISO_SNAPSHOT)
        WT_ERR_MSG(
          session, ENOTSUP, "not supported in read-committed or read-uncommitted transactions");
    if (F_ISSET(session->txn, WT_TXN_AUTOCOMMIT))
        WT_ERR_MSG(session, ENOTSUP, "not supported in implicit transactions");

    if (!F_ISSET(cursor, WT_CURSTD_KEY_INT) || !F_ISSET(cursor, WT_CURSTD_VALUE_INT)) {
        WT_ERR(__btcur_bounds_contains_key(
          session, cursor, &cursor->key, cursor->recno, &key_out_of_bounds, NULL));
        if (key_out_of_bounds)
            WT_ERR(WT_NOTFOUND);

        /*
         * If we have a page pinned, search it before descending from the root. This attempt is made
         * only on the initial pass: the retry path releases the page, so re-checking would examine
         * a stale reference.
         */
        valid = leaf_found = false;
        if (__cursor_page_pinned(cbt, true)) {
            __wt_txn_cursor_op(session);
            WT_ERR(__cursor_search(cbt, cbt->ref, &leaf_found, false));
            if (leaf_found && cbt->compare == 0) {
                WT_ERR(__curfile_update_check(cbt));
                WT_ERR(__wti_cursor_valid(cbt, &valid, false));
            }
        }
        if (!valid) {
retry:
            WT_ERR(__wt_cursor_localkey(cursor));
            WT_ERR(__wt_cursor_func_init(cbt, true));
            WT_ERR(__cursor_search(cbt, NULL, NULL, false));
            if (cbt->compare != 0)
                WT_ERR(WT_NOTFOUND);
            WT_ERR(__curfile_update_check(cbt));
            WT_ERR(__wti_cursor_valid(cbt, &valid, false));
            if (!valid)
                WT_ERR(WT_NOTFOUND);
        }
        WT_ERR(__cursor_kv_return(cbt, cbt->upd_value));
    }

    WT_ERR(__wt_modify_pack(cursor, entries, nentries, &modify));

    __wt_modify_max_memsize_unpacked(
      entries, nentries, cursor->value_format, cursor->value.size, &max_memsize);

    WT_ERR(__wt_buf_set_and_grow(
      session, &cursor->value, cursor->value.data, cursor->value.size, max_memsize));

    orig = cursor->value.size;
    WT_ERR(__wt_modify_apply_item(session, cursor->value_format, &cursor->value, modify->data));
    new = cursor->value.size;
    WT_ERR(__cursor_size_chk(session, &cursor->value));
    WT_ERR(__cursor_disagg_size_chk(session, &cursor->key, &cursor->value));

    WT_STAT_CONN_DSRC_INCRV(
      session, cursor_update_bytes_changed, new > orig ? new - orig : orig - new);

    /*
     * WT_CURSOR.modify is update-without-overwrite.
     *
     * Use the modify buffer as the update if the data package saves us some memory and the update
     * chain is under the limit, else use the complete value.
     */
    overwrite = F_ISSET(cursor, WT_CURSTD_OVERWRITE);
    F_CLR(cursor, WT_CURSTD_OVERWRITE);
    if (cursor->value.size <= 64 || __cursor_chain_needs_full_upd(cbt))
        ret = __btcur_update(cbt, &cursor->value, WT_UPDATE_STANDARD);
    else
        ret = __btcur_update(cbt, modify, WT_UPDATE_MODIFY);
    if (overwrite)
        F_SET(cursor, WT_CURSTD_OVERWRITE);

    /*
     * We have our own cursor state restoration because we've modified the cursor before calling the
     * underlying cursor update function and we need to restore it to its original state. This means
     * multiple calls to reset the cursor, but that shouldn't be a problem.
     */
    if (ret != 0) {
err:
        if (ret == WT_RESTART) {
            __cursor_restart(session, &yield_count, &sleep_usecs);
            goto retry;
        }
        WT_TRET(__cursor_reset(cbt));
        __cursor_state_restore(cursor, &state);
    }

    __wt_scr_free(session, &modify);
    return (ret);
}

/*
 * __wt_btcur_reserve --
 *     Reserve a record in the tree.
 */
int
__wt_btcur_reserve(WT_CURSOR_BTREE *cbt, bool overwrite)
{
    WT_CURSOR *cursor;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    bool old_overwrite;

    cursor = &cbt->iface;
    session = CUR2S(cbt);

    WT_STAT_CONN_DSRC_INCR(session, cursor_reserve);

    /*
     * WT_CURSOR.reserve uses a special update type. Temporarily configure the overwrite flag (e.g.
     * followers pass true so that reserve succeeds when the key exists only in the stable table and
     * we update the ingest one).
     */
    old_overwrite = F_ISSET(cursor, WT_CURSTD_OVERWRITE);
    overwrite ? F_SET(cursor, WT_CURSTD_OVERWRITE) : F_CLR(cursor, WT_CURSTD_OVERWRITE);
    ret = __btcur_update(cbt, NULL, WT_UPDATE_RESERVE);
    old_overwrite ? F_SET(cursor, WT_CURSTD_OVERWRITE) : F_CLR(cursor, WT_CURSTD_OVERWRITE);

    return (ret);
}

/*
 * __wt_btcur_update --
 *     Update a record in the tree.
 */
int
__wt_btcur_update(WT_CURSOR_BTREE *cbt)
{
    WT_BTREE *btree;
    WT_CURSOR *cursor;
    WT_SESSION_IMPL *session;

    btree = CUR2BT(cbt);
    cursor = &cbt->iface;
    session = CUR2S(cbt);

    WT_STAT_CONN_DSRC_INCR(session, cursor_update);
    WT_STAT_CONN_DSRC_INCRV(session, cursor_update_bytes, cursor->key.size + cursor->value.size);

    if (btree->type == BTREE_ROW)
        WT_RET(__cursor_size_chk(session, &cursor->key));
    WT_RET(__cursor_size_chk(session, &cursor->value));
    WT_RET(__cursor_disagg_size_chk(session, &cursor->key, &cursor->value));

    return (__btcur_update(cbt, &cursor->value, WT_UPDATE_STANDARD));
}

/*
 * __wt_btcur_compare --
 *     Return a comparison between two cursors.
 */
int
__wt_btcur_compare(WT_CURSOR_BTREE *a_arg, WT_CURSOR_BTREE *b_arg, int *cmpp)
{
    WT_BTREE *btree;
    WT_CURSOR *a, *b;
    WT_SESSION_IMPL *session;

    btree = CUR2BT(a_arg);
    a = (WT_CURSOR *)a_arg;
    b = (WT_CURSOR *)b_arg;
    session = CUR2S(a_arg);

    /* Confirm both cursors reference the same object. */
    if (CUR2BT(a_arg) != CUR2BT(b_arg))
        WT_RET_MSG(session, EINVAL, "cursors must reference the same object");

    switch (btree->type) {
    case BTREE_COL_VAR:
        /*
         * Compare the interface's cursor record, not the underlying cursor reference: the
         * interface's cursor reference is the one being returned to the application.
         */
        if (a->recno < b->recno)
            *cmpp = -1;
        else if (a->recno == b->recno)
            *cmpp = 0;
        else
            *cmpp = 1;
        break;
    case BTREE_ROW:
        WT_RET(__wt_compare(session, btree->collator, &a->key, &b->key, cmpp));
        break;
    }
    return (0);
}

/*
 * __cursor_equals --
 *     Return if two cursors reference the same row.
 */
static WT_INLINE bool
__cursor_equals(WT_CURSOR_BTREE *a, WT_CURSOR_BTREE *b)
{
    switch (CUR2BT(a)->type) {
    case BTREE_COL_VAR:
        /*
         * Compare the interface's cursor record, not the underlying cursor reference: the
         * interface's cursor reference is the one being returned to the application.
         */
        if (((WT_CURSOR *)a)->recno == ((WT_CURSOR *)b)->recno)
            return (true);
        break;
    case BTREE_ROW:
        if (a->ref != b->ref)
            return (false);
        if (a->ins != NULL || b->ins != NULL) {
            if (a->ins == b->ins)
                return (true);
            break;
        }
        if (a->slot == b->slot)
            return (true);
        break;
    }
    return (false);
}

/*
 * __wt_btcur_equals --
 *     Return an equality comparison between two cursors.
 */
int
__wt_btcur_equals(WT_CURSOR_BTREE *a_arg, WT_CURSOR_BTREE *b_arg, int *equalp)
{
    WT_CURSOR *a, *b;
    WT_SESSION_IMPL *session;
    int cmp;

    a = (WT_CURSOR *)a_arg;
    b = (WT_CURSOR *)b_arg;
    session = CUR2S(a_arg);
    cmp = 0;

    /* Confirm both cursors reference the same object. */
    if (CUR2BT(a_arg) != CUR2BT(b_arg))
        WT_RET_MSG(session, EINVAL, "cursors must reference the same object");

    /*
     * The reason for an equals method is because we can avoid doing a full key comparison in some
     * cases. If both cursors point into the tree, take the fast path, otherwise fall back to the
     * slower compare method; in both cases, return 1 if the cursors are equal, 0 if they are not.
     */
    if (F_ISSET(a, WT_CURSTD_KEY_INT) && F_ISSET(b, WT_CURSTD_KEY_INT))
        *equalp = __cursor_equals(a_arg, b_arg);
    else {
        WT_RET(__wt_btcur_compare(a_arg, b_arg, &cmp));
        *equalp = (cmp == 0) ? 1 : 0;
    }
    return (0);
}

/*
 * __wt_cursor_truncate --
 *     Discard a cursor range from row-store or variable-width column-store tree.
 */
int
__wt_cursor_truncate(WT_CURSOR_BTREE *start, WT_CURSOR_BTREE *stop,
  int (*rmfunc)(WT_CURSOR_BTREE *, const WT_ITEM *, u_int))
{
    WT_DECL_RET;
    WT_SESSION_IMPL *session = CUR2S(start);
    size_t records_truncated = 0;
    uint64_t sleep_usecs = 0, yield_count = 0;
    const bool fast_truncate = !FLD_ISSET(S2C(session)->debug.flags, WT_CONN_DEBUG_SLOW_TRUNCATE);

/*
 * First, call the cursor search method to re-position the cursor: we may not have a cursor position
 * (if the higher-level truncate code switched the cursors to have an "external" cursor key, and
 * because we don't save a copy of the page's write generation information, which we need to remove
 * records).
 *
 * Once that's done, we can delete records without a full search, unless we encounter a restart
 * error because the page was modified by some other thread of control; in that case, repeat the
 * full search to refresh the page's modification information.
 *
 * If this is a row-store, we delete leaf pages having no overflow items without reading them; for
 * that to work, we have to ensure we read the page referenced by the ending cursor, since we may be
 * deleting only a partial page at the end of the truncation. Our caller already fully instantiated
 * the end cursor, so we know that page is pinned in memory and we can proceed without concern.
 */
retry:
    WT_ERR(__wt_btcur_search(start));
    WT_ASSERT(session, F_MASK((WT_CURSOR *)start, WT_CURSTD_KEY_SET) == WT_CURSTD_KEY_INT);

    for (;;) {
        WT_ERR(rmfunc(start, NULL, WT_UPDATE_TOMBSTONE));
        ++records_truncated;

        if (stop != NULL && __cursor_equals(start, stop)) {
            WT_STAT_CONN_INCRV(session, cursor_truncate_keys_deleted, records_truncated);
            return (0);
        }

        if ((ret = __wt_btcur_next(start, fast_truncate)) == WT_NOTFOUND) {
            WT_STAT_CONN_INCRV(session, cursor_truncate_keys_deleted, records_truncated);
            return (0);
        }
        WT_ERR(ret);

        start->compare = 0; /* Exact match */
    }

err:
    if (ret == WT_RESTART) {
        __cursor_restart(session, &yield_count, &sleep_usecs);
        goto retry;
    }
    return (ret == WT_NOTFOUND ? WT_ROLLBACK : ret);
}

/*
 * __wt_btcur_range_truncate --
 *     Discard a cursor range from the tree.
 */
int
__wt_btcur_range_truncate(WT_TRUNCATE_INFO *trunc_info)
{
    WT_CURSOR_BTREE *start, *stop;
    WT_DECL_RET;
    WT_SESSION_IMPL *session;
    bool logging;

    session = trunc_info->session;
    logging = __wt_txn_log_op_check(session);
    start = (WT_CURSOR_BTREE *)trunc_info->start;
    stop = (WT_CURSOR_BTREE *)trunc_info->stop;

    WT_STAT_DSRC_INCR(session, cursor_truncate);

    WT_RET(__wt_txn_autocommit_check(session));

    /*
     * For recovery, log the start and stop keys for a truncate operation, not the individual
     * records removed. On the other hand, for rollback we need to keep track of all the in-memory
     * operations.
     *
     * We deal with this here by logging the truncate range first, then (in the logging code)
     * disabling writing of the in-memory remove records to disk.
     */
    if (logging)
        WT_RET(__wt_txn_truncate_log(trunc_info));

    /*
     * The underlying cursor comparison routine requires cursors be fully instantiated when
     * truncating row-store objects because it's comparing page and/or skiplist positions, not keys.
     * (Key comparison would work, it's only that a key comparison would be relatively expensive,
     * especially with custom collators. Column-store objects have record number keys, so the key
     * comparison is cheap.) The session truncate code did cursor searches when setting up the
     * truncate so we're good to go: if that ever changes, we'd need to do something here to ensure
     * a fully instantiated cursor.
     */
    if (F_ISSET(session, WT_SESSION_NON_TRANSACTIONAL_TRUNCATE)) {
        /*
         * A non-transactional truncate writes globally visible tombstones that cannot be rolled
         * back, so it must not be logged: there would be no in-memory operations to undo on
         * recovery. It is only allowed for clearing the ingest table during step-up.
         */
        WT_ASSERT(session, !logging);
        WT_ASSERT(session, F_ISSET(CUR2BT(start), WT_BTREE_GARBAGE_COLLECT));
        WT_ERR(__wt_cursor_truncate(start, stop, __cursor_truncate_nontxn));
    } else
        WT_ERR(__wt_cursor_truncate(start, stop, __cursor_modify));

err:
    if (logging)
        __wt_txn_truncate_end(session);
    return (ret);
}

/*
 * __wt_btcur_init --
 *     Initialize a cursor used for internal purposes.
 */
void
__wt_btcur_init(WT_SESSION_IMPL *session, WT_CURSOR_BTREE *cbt)
{
    memset(cbt, 0, sizeof(WT_CURSOR_BTREE));

    cbt->iface.session = &session->iface;
    cbt->dhandle = session->dhandle;
}

/*
 * __wt_btcur_open --
 *     Open a btree cursor.
 */
void
__wt_btcur_open(WT_CURSOR_BTREE *cbt)
{
    cbt->row_key = &cbt->_row_key;
    cbt->tmp = &cbt->_tmp;
    cbt->modify_update = &cbt->_modify_update;
    cbt->upd_value = &cbt->_upd_value;

    /* Initialize the value. */
    cbt->upd_value->type = WT_UPDATE_INVALID;
    WT_TIME_WINDOW_INIT(&cbt->upd_value->tw);

#ifdef HAVE_DIAGNOSTIC
    cbt->lastkey = &cbt->_lastkey;
    cbt->lastrecno = WT_RECNO_OOB;
    cbt->lastref = NULL;
    cbt->lastslot = UINT32_MAX;
    cbt->lastins = NULL;
#endif
}

/*
 * __cursor_batch_items_free --
 *     Free an array of batch items, and the buffers they own.
 */
static void
__cursor_batch_items_free(WT_SESSION_IMPL *session, WT_ITEM **itemsp, size_t *allocatedp)
{
    if (*itemsp != NULL) {
        WT_ASSERT(session, *allocatedp > 0);
        for (size_t i = 0; i < *allocatedp / sizeof(WT_ITEM); i++)
            __wt_buf_free(session, &(*itemsp)[i]);
        __wt_free(session, *itemsp);
        *allocatedp = 0;
    } else
        WT_ASSERT(session, *allocatedp == 0);
}

/*
 * __wt_btcur_free_cached_memory --
 *     Discard internal buffers held by this cursor.
 */
void
__wt_btcur_free_cached_memory(WT_CURSOR_BTREE *cbt)
{
    WT_SESSION_IMPL *session = CUR2S(cbt);

    __wt_buf_free(session, &cbt->_row_key);
    __wt_buf_free(session, &cbt->_tmp);
    __wt_buf_free(session, &cbt->_modify_update.buf);
    __wt_buf_free(session, &cbt->_upd_value.buf);

    __cursor_batch_items_free(session, &cbt->batch_keys, &cbt->batch_keys_allocated);
    __cursor_batch_items_free(session, &cbt->batch_values, &cbt->batch_values_allocated);
}

/*
 * __wt_btcur_close --
 *     Close a btree cursor.
 */
int
__wt_btcur_close(WT_CURSOR_BTREE *cbt, bool lowlevel)
{
    WT_DECL_RET;

    /*
     * The in-memory split, history store table, and fast-truncate instantiation code creates
     * low-level btree cursors to search/modify leaf pages. Those cursors don't hold hazard
     * pointers, nor are they counted in the session handle's cursor count. Skip the usual cursor
     * tear-down in that case.
     */
    if (!lowlevel)
        ret = __cursor_reset(cbt);

    __wt_btcur_free_cached_memory(cbt);

#ifdef HAVE_DIAGNOSTIC
    __wt_buf_free(CUR2S(cbt), &cbt->_lastkey);
#endif

    return (ret);
}

/*
 * __wti_btcur_bounds_position --
 *     An unpositioned bounded cursor need to start its cursor next and prev walk from the lower or
 *     upper bound depending on which direction it is going. This function calls cursor row search
 *     or cursor col search to position the cursor appropriately.
 */
int
__wti_btcur_bounds_position(
  WT_SESSION_IMPL *session, WT_CURSOR_BTREE *cbt, bool next, bool *need_walkp)
{

    WT_CURSOR *cursor;
    WT_ITEM *bound;
    bool valid;

    valid = false;
    *need_walkp = false;
    cursor = &cbt->iface;
    bound = next ? &cursor->lower_bound : &cursor->upper_bound;

    if (next)
        WT_STAT_CONN_DSRC_INCR(session, cursor_bounds_next_unpositioned);
    else
        WT_STAT_CONN_DSRC_INCR(session, cursor_bounds_prev_unpositioned);

    WT_ASSERT(session, WT_DATA_IN_ITEM(bound));
    __wt_cursor_set_raw_key(cursor, bound);

    if (CUR2BT(cursor)->type == BTREE_ROW) {
        WT_RET(__cursor_row_search(cbt, false, NULL, NULL));
        if (cbt->compare == 0) {
            /*
             * If our compare value is 0 we found the exact key we were looking for, if the bound we
             * are searching for is inclusive we can return it without walking.
             */
            if (F_ISSET(
                  cursor, next ? WT_CURSTD_BOUND_LOWER_INCLUSIVE : WT_CURSTD_BOUND_UPPER_INCLUSIVE))
                WT_RET(__wti_cursor_valid(cbt, &valid, false));
            else
                *need_walkp = true;
        } else if ((cbt->compare > 0 && next) || (cbt->compare < 0 && !next)) {
            /*
             * We landed on the other side of the search key with respect to the direction.
             *
             * We need to check if the relevant bound is being honored. In the case of next that
             * would be the upper bound, and prev would be the lower bound. We could optimize the
             * call to cursor valid and have it only check a single bound, but we would need to
             * indicate the bound and direction.
             */
            WT_RET(__wti_cursor_valid(cbt, &valid, true));
        } else {
            /*
             * In the case of a next traversal we are positioned before the lower bounded, in the
             * case of a prev traversal we are positioned after the upper bound. This is valid as
             * such we need to keep walking.
             *
             * We are making the assumption that the actual key which the bound is equal to doesn't
             * exist as if it does we could in theory walk onto that. However if it did exist we
             * should've returned it in the cursor row search and thus have had a cbt compare value
             * of 0. Either way we check the assumption later with an assertion.
             */
            WT_ASSERT(session, (cbt->compare < 0 && next) || (cbt->compare > 0 && !next));
            *need_walkp = true;
        }
    } else {
        /* Column store bound comparisons are fast and don't require optimization. */
        WT_RET(__cursor_col_search(cbt, NULL, NULL));
        WT_RET(__wti_cursor_valid(cbt, &valid, true));
    }

    /*
     * Clear the cursor key set flag, as we don't want to return the internal set key to the user.
     */
    F_CLR(cursor, WT_CURSTD_KEY_SET);
    /* If the record is valid, set the cursor's key to the record. */
    if (valid)
        WT_RET(__wt_key_return(cbt));
    else
        *need_walkp = true;
    return (0);
}
