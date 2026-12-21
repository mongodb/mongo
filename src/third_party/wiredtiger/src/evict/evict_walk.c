/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

/*
 * Eviction walk: tree traversal to find and score candidate pages, push them into the LRU queues,
 * and manage per-tree walk state.
 *
 * __wti_evict_walk is the top-level entry point called by __wti_evict_lru_walk. It selects the
 * next data handle to walk via __evict_walk_choose_dhandle (round-robin with a bias toward trees
 * that dominate the cache), then delegates to __evict_walk_tree for the actual page scan.
 *
 * __evict_walk_tree traverses the btree from the saved walk point, calling __evict_try_queue_page
 * for each visited ref. Pages that meet dirty/update/read-gen criteria are scored by
 * __evict_entry_priority and inserted into the queue by __wti_evict_push_candidate. The walk
 * target (how many slots to fill per visit) is computed by __evict_walk_target and adjusted by
 * cache pressure flags.
 *
 * Walk position is preserved across passes using normalized positions (npos / soft pointers).
 * __evict_clear_walk saves the current ref's position before releasing it, and
 * __evict_try_restore_walk_position restores descent to approximately the same point on the next
 * pass. __wti_evict_clear_walk_and_saved_tree_if_current_locked and
 * __wti_evict_clear_all_walks_and_saved_tree are called from the exclusive-eviction path to
 * abandon all in-progress walks before a tree is locked for file eviction.
 */
#include "wt_internal.h"

static int __evict_clear_walk(WT_SESSION_IMPL *, bool);
static int __evict_walk_tree(WT_SESSION_IMPL *, WTI_EVICT_QUEUE *, u_int, u_int *);

/*
 * __evict_clear_walk --
 *     Clear a single walk point and remember its position as a soft pointer if clear_pos is unset.
 */
static int
__evict_clear_walk(WT_SESSION_IMPL *session, bool clear_pos)
{
    WT_BTREE *btree;
    WT_DECL_RET;
    WT_EVICT *evict;
    WT_REF *ref;
#define PATH_STR_MAX 1024
    char path_str[PATH_STR_MAX];
    const char *where;
    size_t path_str_offset;
    double pos;

    btree = S2BT(session);
    evict = S2C(session)->evict;

    WT_ASSERT(session, FLD_ISSET(session->lock_flags, WT_SESSION_LOCKED_PASS));

    if ((ref = __wt_atomic_load_ptr_relaxed(&btree->evict_ref)) == NULL)
        return (0);

    if (!evict->use_npos_in_pass || clear_pos)
        WT_STAT_CONN_INCR(session, eviction_walks_abandoned);

    /*
     * Clear evict_ref before releasing it in case that forces eviction (we assert that we never try
     * to evict the current eviction walk point).
     */
    __wt_atomic_store_ptr_relaxed(&btree->evict_ref, NULL);

    if (evict->use_npos_in_pass) {
        /* If soft pointers are in use, remember the page's position unless clear_pos is set. */
        if (clear_pos)
            __wt_evict_clear_npos(btree);
        else {
            /*
             * Remember the last position before clearing it so that we can restart from about the
             * same point later. evict_saved_ref_check is used as an opaque page id to compare with
             * it upon restoration for the purpose of stats.
             */
            btree->evict_saved_ref_check = (uint64_t)ref;

            if (F_ISSET(ref, WT_REF_FLAG_LEAF)) {
                /* If we're at a leaf page, use the middle of the page. */
                pos = WT_NPOS_MID;
                where = "MIDDLE";
            } else {
                /*
                 * If we're at an internal page, then we've just finished all its leafs, so get the
                 * position of the very beginning or the very end of it depending on the direction
                 * of walk.
                 */
                if (btree->evict_start_type == WT_EVICT_WALK_NEXT ||
                  btree->evict_start_type == WT_EVICT_WALK_RAND_NEXT) {
                    pos = WT_NPOS_RIGHT;
                    where = "RIGHT";
                } else {
                    pos = WT_NPOS_LEFT;
                    where = "LEFT";
                }
            }
            if (!WT_VERBOSE_LEVEL_ISSET(session, WT_VERB_EVICTION, WT_VERBOSE_DEBUG_1))
                btree->evict_pos = __wt_page_npos(session, ref, pos, NULL, NULL, 0);
            else {
                btree->evict_pos =
                  __wt_page_npos(session, ref, pos, path_str, &path_str_offset, PATH_STR_MAX);
                __wt_verbose_debug1(session, WT_VERB_EVICTION,
                  "Evict walk point memorized at position %lf %s of %s page %s ref %p",
                  btree->evict_pos, where, F_ISSET(ref, WT_REF_FLAG_INTERNAL) ? "INTERNAL" : "LEAF",
                  path_str, (void *)ref);
            }
        }
    }

    WT_WITH_DHANDLE(evict->walk_session, session->dhandle,
      (ret = __wt_page_release(evict->walk_session, ref, WT_READ_NO_EVICT)));
    return (ret);
#undef PATH_STR_MAX
}

/*
 * __wti_evict_clear_all_walks_and_saved_tree --
 *     Clear the eviction walk points for all files a session is waiting on.
 */
int
__wti_evict_clear_all_walks_and_saved_tree(WT_SESSION_IMPL *session)
{
    WT_CONNECTION_IMPL *conn;
    WT_DATA_HANDLE *dhandle;
    WT_DECL_RET;
    WT_EVICT *evict;

    conn = S2C(session);
    evict = conn->evict;

    /*
     * The walk session's hazard pointers are all held by walk points, one each, and clearing a walk
     * point releases its own. Stop once none is left: either no tree had a walk point, or the last
     * one was cleared.
     */
    TAILQ_FOREACH (dhandle, &conn->dhqh, q) {
        if (__wt_atomic_load_uint32_relaxed(&evict->walk_session->hazards.num_active) == 0)
            break;
        if (WT_DHANDLE_BTREE(dhandle)) {
            ((WT_BTREE *)dhandle->handle)->evict_walk_ends = 0;
            WT_WITH_DHANDLE(session, dhandle, WT_TRET(__evict_clear_walk(session, true)));
        }
    }

#ifdef HAVE_DIAGNOSTIC
    if (ret == 0)
        TAILQ_FOREACH (dhandle, &conn->dhqh, q)
            WT_ASSERT(session,
              !WT_DHANDLE_BTREE(dhandle) ||
                __wt_atomic_load_ptr_relaxed(&((WT_BTREE *)dhandle->handle)->evict_ref) == NULL);
#endif

    /*
     * The scan resets a tree's end count when it moves on from the tree. The saved walk tree is
     * dropped here without the scan moving on, so reset its count.
     */
    if ((dhandle = evict->walk_tree) != NULL && WT_DHANDLE_BTREE(dhandle))
        ((WT_BTREE *)dhandle->handle)->evict_walk_ends = 0;
    __wti_evict_set_saved_walk_tree(session, NULL);
    return (ret);
}

/*
 * __wti_evict_clear_walk_and_saved_tree_if_current_locked --
 *     Clear single walk points and clear the walk tree if it's the current session's dhandle.
 */
int
__wti_evict_clear_walk_and_saved_tree_if_current_locked(WT_SESSION_IMPL *session)
{
    WT_ASSERT_SPINLOCK_OWNED(session, &S2C(session)->evict->evict_pass_lock);
    if (session->dhandle == S2C(session)->evict->walk_tree)
        __wti_evict_set_saved_walk_tree(session, NULL);
    return (__evict_clear_walk(session, false));
}

/*
 * __evict_entry_priority --
 *     Get the adjusted read generation for an eviction entry.
 */
static WT_INLINE uint64_t
__evict_entry_priority(WT_SESSION_IMPL *session, WT_REF *ref)
{
    WT_BTREE *btree;
    WT_PAGE *page;
    uint64_t read_gen;

    btree = S2BT(session);
    page = ref->page;

    /* Any page set to the evict_soon or wont_need generation should be discarded. */
    if (__wti_evict_readgen_is_soon_or_wont_need(&page->read_gen))
        return (WT_READGEN_EVICT_SOON);

    /* Pages with a retained reconciliation image can be replaced with a clean in-memory image. */
    if (__wt_page_evict_swap(page))
        return (WT_READGEN_EVICT_SOON);

    /* Any page from a dead tree is a great choice. */
    if (F_ISSET(btree->dhandle, WT_DHANDLE_DEAD))
        return (WT_READGEN_EVICT_SOON);

    /* Any empty page (leaf or internal), is a good choice. */
    if (__wt_page_is_empty(page))
        return (WT_READGEN_EVICT_SOON);

    /* Any large page in memory is likewise a good choice. */
    if (__wt_atomic_load_size_relaxed(&page->memory_footprint) > btree->splitmempage)
        return (WT_READGEN_EVICT_SOON);

    /*
     * The base read-generation is skewed by the eviction priority. Internal pages are also
     * adjusted, we prefer to evict leaf pages.
     */
    if (page->modify != NULL && F_ISSET(S2C(session)->evict, WT_EVICT_CACHE_DIRTY) &&
      !F_ISSET(S2C(session)->evict, WT_EVICT_CACHE_CLEAN))
        read_gen = __wt_atomic_load_uint64_relaxed(&page->modify->update_txn);
    else
        read_gen = __wt_atomic_load_uint64_relaxed(&page->read_gen);

    read_gen += btree->evict_priority;

#define WT_EVICT_INTL_SKEW WT_THOUSAND
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL))
        read_gen += WT_EVICT_INTL_SKEW;

    return (read_gen);
}

/*
 * __evict_walk_choose_dhandle --
 *     Randomly select a dhandle for the next eviction walk
 */
static void
__evict_walk_choose_dhandle(WT_SESSION_IMPL *session, WT_DATA_HANDLE **dhandle_p)
{
    WT_CONNECTION_IMPL *conn;
    WT_DATA_HANDLE *dhandle;
    u_int dh_bucket_count, rnd_bucket, rnd_dh;

    conn = S2C(session);

    WT_ASSERT(session, __wt_rwlock_islocked(session, &conn->dhandle_lock));

#undef RANDOM_DH_SELECTION_ENABLED

#ifdef RANDOM_DH_SELECTION_ENABLED
    *dhandle_p = NULL;

    /*
     * If we don't have many dhandles, most hash buckets will be empty. Just pick a random dhandle
     * from the list in that case.
     */
    if (conn->dhandle_count < conn->dh_hash_size / 4) {
        rnd_dh = __wt_random(&session->rnd_random) % conn->dhandle_count;
        dhandle = TAILQ_FIRST(&conn->dhqh);
        for (; rnd_dh > 0; rnd_dh--)
            dhandle = TAILQ_NEXT(dhandle, q);
        *dhandle_p = dhandle;
        return;
    }

    /*
     * Keep picking up a random bucket until we find one that is not empty.
     */
    do {
        rnd_bucket = __wt_random(&session->rnd_random) & (conn->dh_hash_size - 1);
    } while ((dh_bucket_count = conn->dh_bucket_count[rnd_bucket]) == 0);

    /* We can't pick up an empty bucket with a non zero bucket count. */
    WT_ASSERT(session, !TAILQ_EMPTY(&conn->dhhash[rnd_bucket]));

    /* Pick a random dhandle in the chosen bucket. */
    rnd_dh = __wt_random(&session->rnd_random) % dh_bucket_count;
    dhandle = TAILQ_FIRST(&conn->dhhash[rnd_bucket]);
    for (; rnd_dh > 0; rnd_dh--)
        dhandle = TAILQ_NEXT(dhandle, hashq);
#else
    /* Just step through dhandles. */
    dhandle = *dhandle_p;
    if (dhandle != NULL)
        dhandle = TAILQ_NEXT(dhandle, q);
    if (dhandle == NULL) {
        dhandle = TAILQ_FIRST(&conn->dhqh);
        WT_STAT_CONN_INCR(session, eviction_dhandle_complete_walk);
    }

    WT_UNUSED(dh_bucket_count);
    WT_UNUSED(rnd_bucket);
    WT_UNUSED(rnd_dh);
#endif

    *dhandle_p = dhandle;
}

/*
 * __evict_btree_dominating_cache --
 *     Return if a single btree is occupying at least half of any of our target's cache usage. Only
 *     the dimensions selected by the given eviction flags are considered.
 */
static WT_INLINE bool
__evict_btree_dominating_cache(WT_SESSION_IMPL *session, WT_BTREE *btree, uint32_t flags)
{
    WT_CACHE *cache;
    WT_EVICT *evict;
    uint64_t bytes_dirty;
    uint64_t bytes_max;

    cache = S2C(session)->cache;
    evict = S2C(session)->evict;
    bytes_max = S2C(session)->cache_size + 1;

    if (LF_ISSET(WT_EVICT_CACHE_CLEAN) &&
      __wt_cache_bytes_plus_overhead(cache, __wt_atomic_load_uint64_relaxed(&btree->bytes_inmem)) >
        (uint64_t)(0.5 * __wt_atomic_load_double_relaxed(&evict->eviction_target) *
          (bytes_max + __wt_atomic_load_uint64_relaxed(&cache->bytes_shared_dsk_duplicate))) /
          100)
        return (true);

    if (LF_ISSET(WT_EVICT_CACHE_DIRTY)) {
        bytes_dirty = __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_intl) +
          __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_leaf);
        if (__wt_cache_bytes_plus_overhead(cache, bytes_dirty) >
          (uint64_t)(0.5 * __wt_atomic_load_double_relaxed(&evict->eviction_dirty_target) *
            bytes_max) /
            100)
            return (true);
    }
    if (LF_ISSET(WT_EVICT_CACHE_UPDATES) &&
      __wt_cache_bytes_plus_overhead(
        cache, __wt_atomic_load_uint64_relaxed(&btree->bytes_updates)) >
        (uint64_t)(0.5 * __wt_atomic_load_double_relaxed(&evict->eviction_updates_target) *
          bytes_max) /
          100)
        return (true);

    return (false);
}

/*
 * __evict_disagg_btree_skip_count --
 *     Count the number of skipped ingest btrees and stable btrees in disagg
 */
static WT_INLINE void
__evict_disagg_btree_skip_count(WT_SESSION_IMPL *session, WT_BTREE *btree)
{
    if (__wt_conn_is_disagg(session)) {
        if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
            WT_STAT_CONN_INCR(session, eviction_server_skip_ingest_trees);
        else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
            WT_STAT_CONN_INCR(session, eviction_server_skip_stable_trees);
    }
}

/*
 * __evict_btree_has_interest --
 *     Return true if the btree in the session's data handle has bytes of interest for the current
 *     eviction mode: evictable bytes (excluding the root page) when looking for clean pages, dirty
 *     leaf bytes when looking for dirty pages, update bytes when looking for pages with updates.
 */
static WT_INLINE bool
__evict_btree_has_interest(WT_SESSION_IMPL *session)
{
    WT_EVICT *evict;

    evict = S2C(session)->evict;

    return ((F_ISSET(evict, WT_EVICT_CACHE_CLEAN) && __wt_btree_bytes_evictable(session) > 0) ||
      (F_ISSET(evict, WT_EVICT_CACHE_DIRTY) && __wt_btree_dirty_leaf_inuse(session) > 0) ||
      (F_ISSET(evict, WT_EVICT_CACHE_UPDATES) && __wt_btree_bytes_updates(session) > 0));
}

/*
 * __wti_evict_walk --
 *     Fill in the array by walking the next set of pages, and return the time spent walking trees
 *     and waiting for the handle list lock.
 */
int
__wti_evict_walk(WT_SESSION_IMPL *session, WTI_EVICT_QUEUE *queue, uint64_t *tree_walk_nsp,
  uint64_t *lock_wait_nsp)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    WT_CONNECTION_IMPL *conn;
    WT_DATA_HANDLE *dhandle;
    WT_DECL_RET;
    WT_EVICT *evict;
    WT_TRACK_OP_DECL;
    wt_timestamp_t create_epoch;
    uint64_t time_start, time_stop;
    uint32_t dominating_flags, evict_walk_flags, evict_walk_period;
    u_int loop_count, max_entries, retries, slot, start_slot;
    u_int total_candidates;
    bool aggressive, covered, dhandle_list_locked, resume, shutdown, try_publish, wanted;

    WT_TRACK_OP_INIT(session);

    *tree_walk_nsp = *lock_wait_nsp = 0;

    conn = S2C(session);
    cache = conn->cache;
    evict = conn->evict;
    btree = NULL;
    dhandle = NULL;
    dhandle_list_locked = false;
    retries = 0;

    /*
     * Set the starting slot in the queue and the maximum pages added per walk.
     */
    start_slot = slot = queue->evict_entries;
    max_entries = WT_MIN(slot + WTI_EVICT_WALK_INCR, evict->evict_slots);

    /*
     * Another pathological case: if there are only a tiny number of candidate pages in cache, don't
     * put all of them on one queue.
     */
    total_candidates = (u_int)(F_ISSET(evict, WT_EVICT_CACHE_CLEAN | WT_EVICT_CACHE_UPDATES) ?
        __wt_cache_pages_inuse(cache) :
        __wt_atomic_load_uint64_relaxed(&cache->pages_dirty_leaf));
    max_entries = WT_MIN(max_entries, 1 + total_candidates / 2);

retry:
    loop_count = 0;
    shutdown = false;
    while (slot < max_entries && loop_count++ < conn->dhandle_count) {
        /* We're done if shutting down or reconfiguring. */
        if (F_ISSET_ATOMIC_32(conn, WT_CONN_CLOSING)) {
            shutdown = true;
            break;
        }

        /* Eviction server will be suspended if cache pool is reconfiguring. */
        if (F_ISSET_ATOMIC_32(conn, WT_CONN_RECONFIGURING_CACHE_POOL)) {
            shutdown = true;
            break;
        }

        /*
         * If another thread is waiting on the eviction server to clear the walk point in a tree,
         * give up.
         */
        if (__wt_atomic_load_uint32_v_relaxed(&evict->pass_intr) != 0) {
            WT_STAT_CONN_INCR(session, eviction_server_refill_end_interrupted);
            WT_ERR(EBUSY);
        }

        /*
         * Lock the dhandle list to find the next handle and bump its reference count to keep it
         * alive while we sweep.
         */
        if (!dhandle_list_locked) {
            /* The lock attempt only gives up when the walk is interrupted. */
            time_start = WT_STAT_ENABLED(session) ? __wt_clock(session) : 0;
            ret = __wti_evict_lock_handle_list(session);
            if (time_start != 0) {
                time_stop = __wt_clock(session);
                *lock_wait_nsp += WT_CLOCKDIFF_NS(time_stop, time_start);
            }
            if (ret == EBUSY)
                WT_STAT_CONN_INCR(session, eviction_server_refill_end_interrupted);
            WT_ERR(ret);
            dhandle_list_locked = true;
        }

        /* Pick the tree to walk. On entry, resume the tree the last pass stopped on */
        resume = false;
        if (dhandle == NULL) {
            dhandle = evict->walk_tree;
            resume = dhandle != NULL;
        }
        __wti_evict_set_saved_walk_tree(session, NULL);
        btree = dhandle != NULL && WT_DHANDLE_BTREE(dhandle) ? dhandle->handle : NULL;

        /*
         * Stop resuming and clear the walk point once the walk has reached the end of the tree
         * twice as the tree must have been fully traversed.
         */
        if (resume && btree != NULL && btree->evict_walk_ends >= WTI_EVICT_WALK_MAX_ENDS) {
            WT_STAT_CONN_INCR(session, eviction_server_skip_trees_walk_complete);
            WT_WITH_DHANDLE(session, dhandle, ret = __evict_clear_walk(session, true));
            WT_ERR(ret);
            resume = false;
        }
        if (!resume) {
            if (btree != NULL)
                btree->evict_walk_ends = 0;
            __evict_walk_choose_dhandle(session, &dhandle);
        }

        /* If we couldn't find any dhandle, we're done. */
        if (dhandle == NULL)
            break;

        /* Ignore non-btree handles, or handles that aren't open. */
        if (!WT_DHANDLE_BTREE(dhandle) || !F_ISSET(dhandle, WT_DHANDLE_OPEN))
            continue;

        btree = dhandle->handle;

        /* Skip files that don't allow eviction. */
        try_publish = false;
        if (!__wt_btree_eviction_enabled(btree)) {
            /*
             * A disaggregated btree is held out of eviction until it is published. Compare the
             * epochs, which takes no lock, and try publishing the btree below instead of skipping
             * it here.
             */
            create_epoch = __wt_atomic_load_uint64_relaxed(&btree->create_schema_epoch);
            covered = create_epoch != WT_SCHEMA_EPOCH_NONE &&
              create_epoch <= __wt_get_stable_disaggregated_schema_epoch(session);

            try_publish = covered && F_ISSET_ATOMIC_32(btree, WT_BTREE_AWAITS_PUBLISH) &&
              __wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader);
            if (!try_publish) {
                WT_STAT_CONN_INCR(session, eviction_server_skip_trees_eviction_disabled);
                __evict_disagg_btree_skip_count(session, btree);
                continue;
            }
        }

        /*
         * Skip a read-only btree on a pass that isn't looking for clean pages if it holds none of
         * the content the pass is looking for. Most read-only btrees are read-only from open and
         * never dirty, but can hold updates when a fast-truncated page is instantiated. A step-down
         * can make a live btree outdated while it still holds dirty pages and updates that only
         * eviction can discard.
         */
        if ((F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY) ||
              __wt_btree_dhandle_is_outdated_disagg(dhandle, btree)) &&
          !F_ISSET(evict, WT_EVICT_CACHE_CLEAN)) {
            uint64_t bytes_dirty = __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_intl) +
              __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_leaf);
            uint64_t bytes_updates = __wt_atomic_load_uint64_relaxed(&btree->bytes_updates);

            /* Skip a read-only tree unless it holds the content being looked for. */
            if ((!F_ISSET(evict, WT_EVICT_CACHE_DIRTY) || bytes_dirty == 0) &&
              (!F_ISSET(evict, WT_EVICT_CACHE_UPDATES) || bytes_updates == 0)) {
                WT_STAT_CONN_INCR(session, eviction_server_skip_trees_read_only);
                __evict_disagg_btree_skip_count(session, btree);
                continue;
            }
        }

        /* Skip files that are checkpointing if we are only looking for dirty pages. */
        if (WT_BTREE_SYNCING(btree) &&
          !F_ISSET(evict, WT_EVICT_CACHE_CLEAN | WT_EVICT_CACHE_UPDATES)) {
            WT_STAT_CONN_INCR(session, eviction_server_skip_checkpointing_trees);
            __evict_disagg_btree_skip_count(session, btree);
            continue;
        }

        /*
         * Skip disaggregated btrees that have already been visited by the ongoing checkpoint when
         * we are looking only for dirty pages and the cache is not under pressure. Every modified
         * page in such a tree belongs to the next checkpoint and would fail the post-lock recheck,
         * so walking only inflates the worker failure rate. When looking for clean or update pages,
         * or when eviction is aggressive, walk anyway: any candidates the workers can lay hands on
         * are better than starving the cache.
         */
        aggressive = __wt_evict_aggressive(session);
        if (!F_ISSET(evict, WT_EVICT_CACHE_CLEAN | WT_EVICT_CACHE_UPDATES) && !aggressive &&
          __wt_btree_disagg_checkpointed(session, btree)) {
            WT_STAT_CONN_INCR(session, eviction_server_skip_disagg_trees_checkpointed);
            __evict_disagg_btree_skip_count(session, btree);
            continue;
        }

        /*
         * Skip files that are configured to stick in cache until we become aggressive.
         *
         * If the file is contributing heavily to our cache usage then ignore the "stickiness" of
         * its pages.
         */
        if (btree->evict_priority != 0 && !aggressive &&
          !__evict_btree_dominating_cache(session, btree, WT_EVICT_CACHE_ALL)) {
            WT_STAT_CONN_INCR(session, eviction_server_skip_trees_stick_in_cache);
            __evict_disagg_btree_skip_count(session, btree);
            continue;
        }

        if (!evict->use_npos_in_pass) {
            /*
             * Skip files if we have too many active walks.
             *
             * This used to be limited by the configured maximum number of hazard pointers per
             * session. Even though that ceiling has been removed, we need to test eviction with
             * huge numbers of active trees before allowing larger numbers of hazard pointers in the
             * walk session.
             */
            if (__wt_atomic_load_ptr_relaxed(&btree->evict_ref) == NULL &&
              session->hazards.num_active > WTI_EVICT_MAX_TREES) {
                WT_STAT_CONN_INCR(session, eviction_server_skip_trees_too_many_active_walks);
                __evict_disagg_btree_skip_count(session, btree);
                continue;
            }
        }

        /*
         * If the cache walk flags have changed since the prior eviction pass on this tree then
         * reset the walk effectiveness tracking. Imagine a case where only dirty content has been
         * looked for and this tree doesn't have much dirty content. Then eviction starts looking
         * for clean content - this tree might be a cornucopia of good clean candidate pages. This
         * is particularly important for disaggregated connections, where we are using
         * WT_EVICT_MODIFY_COUNT_MIN and WT_DIRTY_PAGE_LOW_PRESSURE_THRESHOLD values to change the
         * priority for this heuristic.
         *
         * Compare only the dimensions being evicted. The remaining flags track pressure levels and
         * the urgent queue, which turn over almost every pass, and resetting on those would leave
         * no effectiveness history at all.
         */
        evict_walk_flags = evict->flags & WT_EVICT_CACHE_ALL;
        if (btree->last_evict_walk_flags != evict_walk_flags) {
            __wt_atomic_store_uint32_relaxed(&btree->evict_walk_period, 0);
            btree->last_evict_walk_flags = evict_walk_flags;
        }

        /*
         * Consider every dimension eviction is targeting, except dirty content in a tree that is
         * syncing: every modified page in such a tree is rejected, so its dirty footprint cannot
         * translate into candidates.
         */
        dominating_flags = evict_walk_flags;
        if (WT_BTREE_SYNCING(btree))
            FLD_CLR(dominating_flags, WT_EVICT_CACHE_DIRTY);

        /*
         * If we are filling the queue, skip files that haven't been useful in the past. The walk
         * period only records that previous walks found few candidates, not what the tree holds
         * now: if the tree dominates the cache usage for a dimension eviction is currently
         * targeting, skipping it can stall eviction entirely, so walk it regardless.
         *
         * A saturated walk period is excluded from that override because it means many consecutive
         * walks of this tree came up short, so the tree's size is not translating into candidates.
         */
        evict_walk_period = __wt_atomic_load_uint32_relaxed(&btree->evict_walk_period);
        btree->evict_walk_dominating = false;
        if (evict_walk_period != 0 && btree->evict_walk_skips++ < evict_walk_period) {
            if (evict_walk_period >= WTI_EVICT_WALK_PERIOD_MAX ||
              !__evict_btree_dominating_cache(session, btree, dominating_flags)) {
                WT_STAT_CONN_INCR(session, eviction_server_skip_trees_not_useful_before);
                __evict_disagg_btree_skip_count(session, btree);
                continue;
            }
            btree->evict_walk_dominating = true;
            WT_STAT_CONN_INCR(session, eviction_server_walk_dominating_cache);
        }

        /*
         * For in-memory btrees, if we are not evicting dirty pages or pages with active updates,
         * walking them serves no purpose. Such pages are not eligible for clean eviction, making
         * the operation unnecessary.
         */
        if (__wt_btree_stays_in_memory(btree) &&
          !F_ISSET(evict, WT_EVICT_CACHE_DIRTY | WT_EVICT_CACHE_UPDATES)) {
            __evict_disagg_btree_skip_count(session, btree);
            continue;
        }

        btree->evict_walk_skips = 0;

        /*
         * Skip a tree with nothing to evict for the current eviction mode without releasing the
         * handle list lock. A tree awaiting publication takes the full path.
         *
         * Looking for clean content counts the tree's evictable bytes, which reads the root page to
         * leave out its size, and a closing thread takes the walk lock before discarding the root.
         * Only try for the lock: a thread disabling eviction holds it while waiting for the
         * eviction server.
         */
        if (!try_publish && !__wt_spin_trylock(session, &evict->evict_walk_lock)) {
            wanted = true;
            if (__wt_btree_eviction_enabled(btree) && btree->root.page != NULL)
                WT_WITH_DHANDLE(session, dhandle, wanted = __evict_btree_has_interest(session));
            __wt_spin_unlock(session, &evict->evict_walk_lock);
            if (!wanted) {
                WT_STAT_CONN_INCR(session, eviction_server_skip_unwanted_tree_early);
                WT_STAT_CONN_INCR(session, eviction_server_skip_unwanted_tree);
                /*
                 * Let a queued writer in, as it may hold the schema lock. The saved walk tree keeps
                 * this handle alive and marks where to resume.
                 */
                if (__wt_rwlock_writer_waiting(&conn->dhandle_lock)) {
                    __wti_evict_set_saved_walk_tree(session, dhandle);
                    __wt_readunlock(session, &conn->dhandle_lock);
                    dhandle_list_locked = false;
                }
                continue;
            }
        }

        __wti_evict_set_saved_walk_tree(session, dhandle);
        __wt_readunlock(session, &conn->dhandle_lock);
        dhandle_list_locked = false;

        /*
         * Publish the btree so eviction can write its pages. The schema lock orders publication
         * against the checkpoint, which selects the btrees to write under that same lock, and
         * against the role transitions. The lock order puts the schema lock before the handle list
         * lock, so this waits for the release above.
         */
        if (try_publish) {
            WT_WITH_DHANDLE(session, dhandle,
              WT_WITH_SCHEMA_LOCK_NOWAIT(
                session, ret, __wt_disagg_btree_publish_for_eviction(session)));

            /* A busy schema lock is not an error here: a later pass publishes the tree. */
            WT_ERR_ERROR_OK(ret, EBUSY, false);
        }

        /*
         * Re-check the "no eviction" flag, used to enforce exclusive access when a handle is being
         * closed.
         *
         * Only try to acquire the lock and simply continue if we fail; the lock is held while the
         * thread turning off eviction clears the tree's current eviction point, and part of the
         * process is waiting on this thread to acknowledge that action.
         *
         * If a handle is being discarded, it will still be marked open, but won't have a root page.
         */
        if (__wt_btree_eviction_enabled(btree) &&
          !__wt_spin_trylock(session, &evict->evict_walk_lock)) {
            if (__wt_btree_eviction_enabled(btree) && btree->root.page != NULL) {
                time_start = WT_STAT_ENABLED(session) ? __wt_clock(session) : 0;
                WT_WITH_DHANDLE(
                  session, dhandle, ret = __evict_walk_tree(session, queue, max_entries, &slot));
                if (time_start != 0) {
                    time_stop = __wt_clock(session);
                    *tree_walk_nsp += WT_CLOCKDIFF_NS(time_stop, time_start);
                }

                WT_ASSERT(session, __wt_session_gen(session, WT_GEN_SPLIT) == 0);
            }
            __wt_spin_unlock(session, &evict->evict_walk_lock);
            WT_ERR(ret);
            /*
             * The saved walk tree holds a session_inuse reference, and eviction won't discard a
             * non-clean page from an outdated tree while any reference is held. Drop it now so the
             * pages just queued can be discarded this pass; the tree keeps its walk position for a
             * later pass.
             */
            if (__wt_btree_dhandle_is_outdated_disagg(dhandle, btree))
                __wti_evict_set_saved_walk_tree(session, NULL);
            /*
             * If there is a checkpoint thread gathering handles, which means it is holding the
             * schema lock, then there is often contention on the evict walk lock with that thread.
             * If eviction is not in aggressive mode, sleep a bit to give the checkpoint thread a
             * chance to gather its handles.
             */
            if (F_ISSET_ATOMIC_32(conn, WT_CONN_CKPT_GATHER) && !aggressive) {
                __wt_sleep(0, 10);
                WT_STAT_CONN_INCR(session, eviction_walk_sleeps);
            }
        }
    }

    /*
     * Repeat the walks a few times if we don't find enough pages. Give up when we have some
     * candidates and we aren't finding more.
     */
    if (slot < max_entries &&
      (retries < 2 ||
        (retries < WT_RETRY_MAX && (slot == queue->evict_entries || slot > start_slot)))) {
        start_slot = slot;
        ++retries;
        goto retry;
    }

    /* Count why the last pass ended; interrupts are counted where they end the walk. */
    if (slot >= max_entries)
        WT_STAT_CONN_INCR(session, eviction_server_refill_end_filled);
    else if (shutdown)
        WT_STAT_CONN_INCR(session, eviction_server_refill_end_shutdown);
    else
        WT_STAT_CONN_INCR(session, eviction_server_refill_end_lap_complete);

err:
    if (dhandle_list_locked)
        __wt_readunlock(session, &conn->dhandle_lock);

    /*
     * If we didn't find any entries on a walk when we weren't interrupted, let our caller know.
     */
    if (queue->evict_entries == slot && __wt_atomic_load_uint32_v_relaxed(&evict->pass_intr) == 0)
        ret = WT_NOTFOUND;

    queue->evict_entries = slot;
    WT_TRACK_OP_END(session);
    return (ret);
}

/*
 * __wti_evict_push_candidate --
 *     Initialize a WTI_EVICT_ENTRY structure with a given page.
 */
bool
__wti_evict_push_candidate(
  WT_SESSION_IMPL *session, WTI_EVICT_QUEUE *queue, WTI_EVICT_ENTRY *evict_entry, WT_REF *ref)
{
    uint16_t new_flags, orig_flags;
    u_int slot;

    /*
     * Threads can race to queue a page (e.g., an ordinary LRU walk can race with a page being
     * queued for urgent eviction).
     */
    orig_flags = new_flags = __wt_atomic_load_uint16_relaxed(&ref->page->flags_atomic);
    FLD_SET(new_flags, WT_PAGE_EVICT_LRU);
    if (orig_flags == new_flags ||
      !__wt_atomic_cas_uint16(&ref->page->flags_atomic, orig_flags, new_flags)) {
        WT_STAT_CONN_INCR(session, eviction_server_push_pages_failed_when_flaging);
        return (false);
    }

    /* Keep track of the maximum slot we are using. */
    slot = (u_int)(evict_entry - queue->evict_queue);
    if (slot >= queue->evict_max)
        queue->evict_max = slot + 1;

    if (evict_entry->ref != NULL)
        __evict_list_clear(session, evict_entry);

    evict_entry->btree = S2BT(session);
    evict_entry->ref = ref;
    evict_entry->score = __evict_entry_priority(session, ref);

    /* Adjust for size when doing dirty eviction. */
    if (F_ISSET(S2C(session)->evict, WT_EVICT_CACHE_DIRTY) &&
      evict_entry->score != WT_READGEN_EVICT_SOON && evict_entry->score != UINT64_MAX &&
      !__wt_page_is_modified(ref->page))
        evict_entry->score += WT_MEGABYTE -
          WT_MIN(WT_MEGABYTE, __wt_atomic_load_size_relaxed(&ref->page->memory_footprint));

    return (true);
}

/*
 * __evict_walk_target --
 *     Calculate how many pages to queue for a given tree.
 */
static uint32_t
__evict_walk_target(WT_SESSION_IMPL *session)
{
    WT_CACHE *cache;
    WT_EVICT *evict;
    uint64_t btree_clean_inuse, btree_dirty_inuse, btree_updates_inuse, bytes_per_slot, cache_inuse;
    uint32_t target_pages, target_pages_clean, target_pages_dirty, target_pages_updates;

    cache = S2C(session)->cache;
    evict = S2C(session)->evict;
    target_pages_clean = target_pages_dirty = target_pages_updates = 0;

/*
 * The minimum number of pages we should consider per tree.
 */
#define MIN_PAGES_PER_TREE 10

    /*
     * The target number of pages for this tree is proportional to the space it is taking up in
     * cache. Round to the nearest number of slots so we assign all of the slots to a tree filling
     * 99+% of the cache (and only have to walk it once).
     */
    if (F_ISSET(evict, WT_EVICT_CACHE_CLEAN)) {
        btree_clean_inuse = __wt_btree_bytes_evictable(session);
        cache_inuse = __wt_cache_bytes_inuse(cache) +
          __wt_cache_bytes_plus_overhead(
            cache, __wt_atomic_load_uint64_relaxed(&cache->bytes_shared_dsk_duplicate));
        bytes_per_slot = 1 + cache_inuse / evict->evict_slots;
        target_pages_clean = (uint32_t)((btree_clean_inuse + bytes_per_slot / 2) / bytes_per_slot);
    }

    if (F_ISSET(evict, WT_EVICT_CACHE_DIRTY)) {
        btree_dirty_inuse = __wt_btree_dirty_leaf_inuse(session);
        cache_inuse = __wt_cache_dirty_leaf_inuse(cache);
        bytes_per_slot = 1 + cache_inuse / evict->evict_slots;
        target_pages_dirty = (uint32_t)((btree_dirty_inuse + bytes_per_slot / 2) / bytes_per_slot);
    }

    if (F_ISSET(evict, WT_EVICT_CACHE_UPDATES)) {
        btree_updates_inuse = __wt_btree_bytes_updates(session);
        cache_inuse = __wt_cache_bytes_updates(cache);
        bytes_per_slot = 1 + cache_inuse / evict->evict_slots;
        target_pages_updates =
          (uint32_t)((btree_updates_inuse + bytes_per_slot / 2) / bytes_per_slot);
    }

    target_pages = WT_MAX(target_pages_clean, target_pages_dirty);
    target_pages = WT_MAX(target_pages, target_pages_updates);

    /*
     * Walk trees with a small fraction of the cache in case there are so many trees that none of
     * them use enough of the cache to be allocated slots. Only skip a tree if it has no bytes of
     * interest.
     */
    if (target_pages == 0 && !__evict_btree_has_interest(session)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_unwanted_tree);
        return (0);
    }

    /*
     * There is some cost associated with walking a tree. If we're going to visit this tree, always
     * look for a minimum number of pages.
     */
    if (target_pages < MIN_PAGES_PER_TREE)
        target_pages = MIN_PAGES_PER_TREE;

    /* If the tree is dead, take a lot of pages. */
    if (F_ISSET(session->dhandle, WT_DHANDLE_DEAD))
        target_pages *= 10;

    return (target_pages);
}

/*
 * __evict_ahead_of_checkpoint --
 *     Return true if eviction can reconcile a page in the tree despite updates newer than the
 *     running checkpoint: the checkpoint has published its snapshot but has not yet reached the
 *     tree. Eviction reconciles under that snapshot, so if the checkpoint would write the page, it
 *     adopts the resulting image instead of reconciling the page itself.
 */
static WT_INLINE bool
__evict_ahead_of_checkpoint(WT_SESSION_IMPL *session, WT_BTREE *btree)
{
    bool published;

    /*
     * The checkpoint keeps writing history store and metadata pages as it checkpoints other trees,
     * so reconciling them ahead of it is wasted work.
     */
    if (!F_ISSET(btree, WT_BTREE_DISAGGREGATED) || WT_IS_HS(btree->dhandle) ||
      WT_IS_ANY_METADATA(btree->dhandle))
        return (false);

    /* Once the checkpoint reaches the tree, its dirty pages belong to the next checkpoint. */
    if (__wt_atomic_load_uint64_acquire(&btree->checkpoint_gen) >=
      __wt_gen(session, WT_GEN_CHECKPOINT))
        return (false);

    /* Only the diagnostic check in the lookup reads the buffer; this caller just tests for NULL. */
#ifdef HAVE_DIAGNOSTIC
    WT_ENTER_GENERATION(session, WT_GEN_HAS_CKPT_SNAPSHOT);
#endif
    published = __wt_ckpt_eviction_snap_current(session) != NULL;
#ifdef HAVE_DIAGNOSTIC
    WT_LEAVE_GENERATION(session, WT_GEN_HAS_CKPT_SNAPSHOT);
#endif
    return (published);
}

/*
 * __evict_skip_dirty_candidate --
 *     Check if eviction should skip the dirty page.
 */
static WT_INLINE bool
__evict_skip_dirty_candidate(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    WT_TXN *txn;
    bool ahead_of_checkpoint;

    btree = S2BT(session);
    conn = S2C(session);
    txn = session->txn;
    ahead_of_checkpoint = false;

    /*
     * If the global transaction state hasn't changed since the last time we tried eviction, it's
     * unlikely we can make progress. This heuristic avoids repeated attempts to evict the same
     * page.
     */
    if (!__wt_page_evict_retry(session, page)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_pages_retry);
        return (true);
    }

    /*
     * If we are under cache pressure, allow evicting pages with newly committed updates to free
     * space. Otherwise, avoid doing that as it may thrash the cache.
     */
    if (F_ISSET(conn->evict, WT_EVICT_CACHE_DIRTY_HARD | WT_EVICT_CACHE_UPDATES_HARD) &&
      F_ISSET(txn, WT_TXN_HAS_SNAPSHOT)) {
        if (!__wt_txn_visible_id(
              session, __wt_atomic_load_uint64_relaxed(&page->modify->update_txn)))
            return (true);
    } else if (__wt_atomic_load_uint64_relaxed(&page->modify->update_txn) >=
      __wt_atomic_load_uint64_v_relaxed(&conn->txn_global.last_running)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_pages_last_running);
        return (true);
    } else if (F_ISSET(conn, WT_CONN_PRECISE_CHECKPOINT)) {
        wt_timestamp_t newest_commit_timestamp =
          __wt_atomic_load_uint64_relaxed(&page->modify->newest_commit_timestamp);
        if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT)) {
            wt_timestamp_t prune_timestamp =
              __wt_atomic_load_uint64_relaxed(&btree->prune_timestamp);
            if (prune_timestamp != WT_TS_NONE && newest_commit_timestamp > prune_timestamp) {
                WT_STAT_CONN_INCR(session, eviction_server_skip_pages_prune_timestamp);
                return (true);
            }
        } else {
            if (newest_commit_timestamp > __wt_txn_pinned_stable_timestamp(session)) {
                if (!__evict_ahead_of_checkpoint(session, btree)) {
                    WT_STAT_CONN_INCR(session, eviction_server_skip_pages_checkpoint_timestamp);
                    return (true);
                }
                ahead_of_checkpoint = true;
            }
        }
    }

    /*
     * For pages that are getting random updates (often index pages), try not to reconcile them too
     * often. It makes better use of I/O if they accumulate more changes between reconciliations
     */
#define WT_EVICT_MODIFY_COUNT_MIN 15 /* Number of modifications since the prior reconciliation */
    /*
     * If the cache is dirty, but not under pressure skip pages with just a few modifications
     * hopefully they can accumulate more changes before being reconciled. The cache has low
     * pressure if cache usage is less than 90% of the eviction dirty trigger threshold. Currently
     * only for disaggregated storage.
     *
     * A read-only or outdated tree is exempt. The only such tree that reaches here with dirty pages
     * is a live btree that a step-down made outdated: nothing will write its pages again, and
     * eviction is the only way those pages are discarded.
     *
     * Ingest trees are also exempt: pruning can reclaim memory without writing a page to storage,
     * even when no more updates arrive.
     *
     * Pages ahead of a running checkpoint are exempt too: the checkpoint writes them regardless.
     */
#define WT_DIRTY_PAGE_LOW_PRESSURE_THRESHOLD \
    0.9 /* Cache usage below 90% of the eviction trigger threshold is considered low pressure */
    if (!ahead_of_checkpoint && __wt_conn_is_disagg(session) &&
      !F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT) && !F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY) &&
      !__wt_btree_is_outdated_disagg(session) &&
      __wt_atomic_load_uint32_relaxed(&page->modify->page_state) < WT_EVICT_MODIFY_COUNT_MIN) {
        double pct_dirty = 0.0, pct_updates = 0.0;
        bool high_pressure = false;

        if (F_ISSET(conn->evict, WT_EVICT_CACHE_DIRTY)) {
            WT_IGNORE_RET(__wt_evict_dirty_needed(session, &pct_dirty));
            high_pressure =
              (pct_dirty > (__wt_atomic_load_double_relaxed(&conn->evict->eviction_dirty_trigger) *
                             WT_DIRTY_PAGE_LOW_PRESSURE_THRESHOLD));
        }

        if (!high_pressure && F_ISSET(conn->evict, WT_EVICT_CACHE_UPDATES)) {
            WT_IGNORE_RET(__wti_evict_updates_needed(session, &pct_updates));
            high_pressure = (pct_updates >
              (__wt_atomic_load_double_relaxed(&conn->evict->eviction_updates_trigger) *
                WT_DIRTY_PAGE_LOW_PRESSURE_THRESHOLD));
        }

        if (!high_pressure)
            return (true);
    }

    if (ahead_of_checkpoint)
        WT_STAT_CONN_INCR(session, eviction_server_pages_queued_ahead_of_checkpoint);
    return (false);
}

/*
 * __evict_get_target_pages --
 *     Calculate the target pages to add to the queue.
 */
static WT_INLINE uint32_t
__evict_get_target_pages(WT_SESSION_IMPL *session, u_int max_entries, uint32_t slot)
{
    WT_BTREE *btree;
    uint32_t remaining_slots, target_pages;

    btree = S2BT(session);

    /*
     * Figure out how many slots to fill from this tree. Note that some care is taken in the
     * calculation to avoid overflow.
     */
    remaining_slots = max_entries - slot;

    /*
     * For this handle, calculate the number of target pages to evict. If the number of target pages
     * is zero, then simply return early from this function.
     *
     * If the progress has not met the previous target, continue using the previous target.
     */
    target_pages = __evict_walk_target(session);

    if ((target_pages == 0) || btree->evict_walk_progress >= btree->evict_walk_target) {
        btree->evict_walk_target = target_pages;
        btree->evict_walk_progress = 0;
    }
    target_pages = btree->evict_walk_target - btree->evict_walk_progress;

    if (target_pages > remaining_slots)
        target_pages = remaining_slots;

    /*
     * Reduce the number of pages to be selected from btrees other than the history store (HS) if
     * the cache pressure is high and HS content dominates the cache. Evicting unclean non-HS pages
     * can generate even more HS content and will not help with the cache pressure, and will
     * probably just amplify it further.
     */
    if (!WT_IS_HS(btree->dhandle) && __wti_evict_hs_dirty(session)) {
        /* If target pages are less than 10, keep it like that. */
        if (target_pages >= 10) {
            target_pages = target_pages / 10;
            WT_STAT_CONN_DSRC_INCR(session, cache_eviction_target_page_reduced);
        }
    }

    if (target_pages != 0) {
        /*
         * These statistics generate a histogram of the number of pages targeted for eviction each
         * round. The range of values here start at MIN_PAGES_PER_TREE as this is the smallest
         * number of pages we can target, unless there are fewer slots available. The aim is to
         * cover the likely ranges of target pages in as few statistics as possible to reduce the
         * overall overhead.
         */
        if (target_pages < MIN_PAGES_PER_TREE) {
            WT_STAT_CONN_INCR(session, cache_eviction_target_page_lt10);
            WT_STAT_DSRC_INCR(session, cache_eviction_target_page_lt10);
        } else if (target_pages < 32) {
            WT_STAT_CONN_INCR(session, cache_eviction_target_page_lt32);
            WT_STAT_DSRC_INCR(session, cache_eviction_target_page_lt32);
        } else if (target_pages < 64) {
            WT_STAT_CONN_INCR(session, cache_eviction_target_page_lt64);
            WT_STAT_DSRC_INCR(session, cache_eviction_target_page_lt64);
        } else if (target_pages < 128) {
            WT_STAT_CONN_INCR(session, cache_eviction_target_page_lt128);
            WT_STAT_DSRC_INCR(session, cache_eviction_target_page_lt128);
        } else {
            WT_STAT_CONN_INCR(session, cache_eviction_target_page_ge128);
            WT_STAT_DSRC_INCR(session, cache_eviction_target_page_ge128);
        }
    }

    return (target_pages);
}

/*
 * __evict_get_min_pages --
 *     Calculate the minimum pages to visit.
 */
static WT_INLINE uint64_t
__evict_get_min_pages(WT_SESSION_IMPL *session, uint32_t target_pages)
{
    WT_CACHE *cache;
    WT_EVICT *evict;
    uint64_t cache_inuse, min_pages, tree_inuse;
    bool cache_share_walk_budget, clean, clean_only;

    cache = S2C(session)->cache;
    evict = S2C(session)->evict;
    clean = F_ISSET(evict, WT_EVICT_CACHE_CLEAN);
    clean_only = clean && !F_ISSET(evict, WT_EVICT_CACHE_DIRTY | WT_EVICT_CACHE_UPDATES);
    cache_share_walk_budget =
      __wt_atomic_load_bool_relaxed(&S2C(session)->evict_config.cache_share_walk_budget);

    /*
     * Examine at least a reasonable number of pages before deciding whether to give up. When we are
     * also looking for dirty pages or updates, search the tree for longer.
     */
    tree_inuse = cache_inuse = 0;
    if (clean)
        WT_STAT_CONN_INCR(session, eviction_target_strategy_clean);
    if (clean && cache_share_walk_budget) {
        cache_inuse = __wt_cache_bytes_inuse(cache);
        if (cache_inuse != 0)
            tree_inuse = __wt_btree_bytes_evictable(session);
    }
    min_pages = __evict_min_walk_pages(
      target_pages, clean, clean_only, cache_share_walk_budget, tree_inuse, cache_inuse);
    if (F_ISSET(evict, WT_EVICT_CACHE_UPDATES))
        WT_STAT_CONN_INCR(session, eviction_target_strategy_updates);
    if (F_ISSET(evict, WT_EVICT_CACHE_DIRTY))
        WT_STAT_CONN_INCR(session, eviction_target_strategy_dirty);

    return (min_pages);
}

/*
 * __evict_try_restore_walk_position --
 *     Try to restore the eviction walk position from saved soft pos. If we can't restore a saved
 *     position, clear the eviction walk position instead.
 */
static WT_INLINE int
__evict_try_restore_walk_position(WT_SESSION_IMPL *session, WT_BTREE *btree, uint32_t walk_flags)
{
#define PATH_STR_MAX 1024
    WT_REF *evict_ref;
    char path_str[PATH_STR_MAX];
    size_t path_str_offset;
    double unused; /* GCC fails to WT_UNUSED() :( */

    if ((evict_ref = __wt_atomic_load_ptr_relaxed(&btree->evict_ref)) != NULL)
        return (0); /* We've got a pointer already */
    if (WT_NPOS_IS_INVALID(btree->evict_pos))
        return (0); /* No restore point */
    WT_RET_ONLY(
      __wt_page_from_npos_for_eviction(session, &evict_ref, btree->evict_pos, 0, walk_flags),
      WT_PANIC);
    __wt_atomic_store_ptr_relaxed(&btree->evict_ref, evict_ref);

    if (evict_ref != NULL &&
      WT_VERBOSE_LEVEL_ISSET(session, WT_VERB_EVICTION, WT_VERBOSE_DEBUG_1)) {
        WT_UNUSED(unused = __wt_page_npos(
                    session, evict_ref, WT_NPOS_MID, path_str, &path_str_offset, PATH_STR_MAX));
        __wt_verbose_debug1(session, WT_VERB_EVICTION,
          "Evict walk point recalled from position %lf %s page %s ref %p", btree->evict_pos,
          F_ISSET(evict_ref, WT_REF_FLAG_INTERNAL) ? "INTERNAL" : "LEAF", path_str,
          (void *)evict_ref);
    }

    WT_STAT_CONN_INCR(session, eviction_restored_pos);
    if (btree->evict_saved_ref_check != 0 && btree->evict_saved_ref_check != (uint64_t)evict_ref)
        WT_STAT_CONN_INCR(session, eviction_restored_pos_differ);

    return (0);
#undef PATH_STR_MAX
}

/*
 * __evict_walk_prepare --
 *     Choose the walk direction and descend to the initial walk point.
 */
static WT_INLINE int
__evict_walk_prepare(WT_SESSION_IMPL *session, uint32_t *walk_flagsp)
{
    WT_BTREE *btree;
    WT_DECL_RET;
    WT_REF *evict_ref;

    btree = S2BT(session);

    *walk_flagsp = WT_READ_EVICT_WALK_FLAGS;
    if (!F_ISSET(session->txn, WT_TXN_HAS_SNAPSHOT))
        FLD_SET(*walk_flagsp, WT_READ_VISIBLE_ALL);

    WT_RET(__evict_try_restore_walk_position(session, btree, *walk_flagsp));

    evict_ref = __wt_atomic_load_ptr_relaxed(&btree->evict_ref);
    if (evict_ref != NULL)
        WT_STAT_CONN_INCR(session, eviction_walk_saved_pos);
    else
        WT_STAT_CONN_INCR(session, eviction_walk_from_root);

    /*
     * Choose a random point in the tree if looking for candidates in a tree with no starting point
     * set. This is mostly aimed at ensuring eviction fairly visits all pages in trees with a lot of
     * in-cache content.
     */
    switch (btree->evict_start_type) {
    case WT_EVICT_WALK_NEXT:
        /* Each time when evict_ref is null, alternate between linear and random walk */
        if (!S2C(session)->evict_config.legacy_page_visit_strategy && evict_ref == NULL &&
          (++btree->linear_walk_restarts) & 1) {
            if (S2C(session)->evict->use_npos_in_pass)
                /* Alternate with rand_prev so that the start of the tree is visited more often */
                goto rand_prev;
            else
                goto rand_next;
        }
        break;
    case WT_EVICT_WALK_PREV:
        /* Each time when evict_ref is null, alternate between linear and random walk */
        if (!S2C(session)->evict_config.legacy_page_visit_strategy && evict_ref == NULL &&
          (++btree->linear_walk_restarts) & 1) {
            if (S2C(session)->evict->use_npos_in_pass)
                /* Alternate with rand_next so that the end of the tree is visited more often */
                goto rand_next;
            else
                goto rand_prev;
        }
        FLD_SET(*walk_flagsp, WT_READ_PREV);
        break;
    case WT_EVICT_WALK_RAND_PREV:
rand_prev:
        FLD_SET(*walk_flagsp, WT_READ_PREV);
    /* FALLTHROUGH */
    case WT_EVICT_WALK_RAND_NEXT:
rand_next:
        if (evict_ref == NULL) {
            for (;;) {
                /* Ensure internal pages indexes remain valid */
                WT_WITH_PAGE_INDEX(session,
                  ret = __wt_random_descent(
                    session, &evict_ref, WT_READ_EVICT_READ_FLAGS, &session->rnd_random));
                if (ret != WT_RESTART)
                    break;
                WT_STAT_CONN_INCR(session, eviction_walk_restart);
            }
            WT_RET_NOTFOUND_OK(ret);
            __wt_atomic_store_ptr_relaxed(&btree->evict_ref, evict_ref);

            if (evict_ref == NULL)
                WT_STAT_CONN_INCR(session, eviction_walk_random_returns_null_position);
        }
        break;
    }

    return (ret);
}

/*
 * __evict_should_give_up_walk --
 *     Check if we should give up on the current walk.
 */
static WT_INLINE bool
__evict_should_give_up_walk(WT_SESSION_IMPL *session, uint64_t pages_seen, uint64_t pages_queued,
  uint64_t min_pages, uint32_t target_pages)
{
    WT_BTREE *btree;
    bool give_up;

    btree = S2BT(session);

    /*
     * Check whether we're finding a good ratio of candidates vs pages seen. Some workloads create
     * "deserts" in trees where no good eviction candidates can be found. Abandon the walk if we get
     * into that situation.
     */
    give_up = !__wt_evict_aggressive(session) && !WT_IS_HS(btree->dhandle) &&
      pages_seen > min_pages &&
      (pages_queued == 0 || (pages_seen / pages_queued) > (min_pages / target_pages));
    if (give_up) {
        /*
         * Try a different walk start point next time if a walk gave up.
         */
        switch (btree->evict_start_type) {
        case WT_EVICT_WALK_NEXT:
            btree->evict_start_type = WT_EVICT_WALK_PREV;
            break;
        case WT_EVICT_WALK_PREV:
            btree->evict_start_type = WT_EVICT_WALK_RAND_PREV;
            break;
        case WT_EVICT_WALK_RAND_PREV:
            btree->evict_start_type = WT_EVICT_WALK_RAND_NEXT;
            break;
        case WT_EVICT_WALK_RAND_NEXT:
            btree->evict_start_type = WT_EVICT_WALK_NEXT;
            break;
        }

        /*
         * We differentiate the reasons we gave up on this walk and increment the stats accordingly.
         */
        if (pages_queued == 0)
            WT_STAT_CONN_INCR(session, eviction_walks_gave_up_no_targets);
        else
            WT_STAT_CONN_INCR(session, eviction_walks_gave_up_ratio);
    }

    return (give_up);
}

/*
 * __evict_try_queue_page --
 *     Check if we should queue the page for eviction. Queue it to the urgent queue or the regular
 *     queue.
 */
static WT_INLINE void
__evict_try_queue_page(WT_SESSION_IMPL *session, WTI_EVICT_QUEUE *queue, WT_REF *ref,
  WT_PAGE *last_parent, WTI_EVICT_ENTRY *evict_entry, bool *urgent_queuedp, bool *queuedp)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    WT_EVICT *evict;
    WT_PAGE *page;
    bool evict_clean, evict_dirty, evict_updates, modified, should_evict_page;

    btree = S2BT(session);
    conn = S2C(session);
    evict = conn->evict;
    page = ref->page;
    modified = __wt_page_is_modified(page);
    *queuedp = false;

    /* Eviction stays disabled on a btree awaiting publication, so the walk never reaches it. */
    WT_ASSERT(session, !F_ISSET_ATOMIC_32(btree, WT_BTREE_AWAITS_PUBLISH));

    /* Don't queue dirty pages in trees during checkpoints. */
    if (modified && WT_BTREE_SYNCING(btree)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_dirty_pages_during_checkpoint);
        return;
    }

    /*
     * It's possible (but unlikely) to visit a page without a read generation, if we race with the
     * read instantiating the page. Set the page's read generation here to ensure a bug doesn't
     * somehow leave a page without a read generation.
     */
    if (__wt_atomic_load_uint64_relaxed(&page->read_gen) == WT_READGEN_NOTSET)
        __wti_evict_read_gen_new(session, page);

    /*
     * Don't queue clean history store pages for updates eviction targets while a precise checkpoint
     * is running, it tends to evict history pages that are needed soon.
     */
    if (WT_IS_HS(btree->dhandle) && F_ISSET(conn, WT_CONN_PRECISE_CHECKPOINT)) {
        if (F_ISSET(evict, WT_EVICT_CACHE_UPDATES) &&
          !F_ISSET(evict, WT_EVICT_CACHE_UPDATES_HARD) && !F_ISSET(evict, WT_EVICT_CACHE_CLEAN) &&
          !modified && __wt_atomic_load_bool_v_relaxed(&conn->txn_global.checkpoint_running)) {
            WT_STAT_CONN_INCR(
              session, eviction_server_skip_history_store_pages_with_updates_during_checkpoint);
            return;
        }
    }

    /* Pages being forcibly evicted go on the urgent queue. */
    if (modified &&
      (__wt_atomic_load_uint64_relaxed(&page->read_gen) == WT_READGEN_EVICT_SOON ||
        __wt_atomic_load_size_relaxed(&page->memory_footprint) >= btree->splitmempage)) {
        WT_STAT_CONN_INCR(session, eviction_pages_queued_oldest);
        if (__wt_evict_page_urgent(session, ref))
            *urgent_queuedp = true;
        return;
    }

    /*
     * If history store dirty content is dominating the cache, we want to prioritize evicting
     * history store pages over other btree pages. This helps in keeping cache contents below the
     * configured cache size during checkpoints where reconciling non-HS pages can generate a
     * significant amount of HS dirty content very quickly.
     */
    if (WT_IS_HS(btree->dhandle) && __wti_evict_hs_dirty(session)) {
        WT_STAT_CONN_INCR(session, eviction_pages_queued_urgent_hs_dirty);
        if (__wt_evict_page_urgent(session, ref))
            *urgent_queuedp = true;
        return;
    }

    /* Pages that are empty or from dead trees are fast-tracked. */
    if (__wt_page_is_empty(page) || F_ISSET(session->dhandle, WT_DHANDLE_DEAD))
        goto fast;

    evict_clean =
      F_ISSET(evict, WT_EVICT_CACHE_CLEAN) && !F_ISSET(btree, WT_BTREE_IN_MEMORY) && !modified;
    evict_dirty = F_ISSET(evict, WT_EVICT_CACHE_DIRTY) && modified;
    evict_updates = F_ISSET(evict, WT_EVICT_CACHE_UPDATES) && __evict_page_updates_candidate(page);
    should_evict_page = evict_clean || evict_dirty || evict_updates;
    /* Skip pages we don't want. */
    if (!should_evict_page) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_unwanted_pages);
        return;
    }

    /*
     * Do not evict a clean metadata page that contains historical data needed to satisfy a reader.
     * Since there is no history store for metadata, we won't be able to serve an older reader if we
     * evict this page.
     */
    if (WT_IS_ANY_METADATA(session->dhandle) && F_ISSET(evict, WT_EVICT_CACHE_CLEAN_HARD) &&
      F_ISSET(ref, WT_REF_FLAG_LEAF) && !modified && page->modify != NULL &&
      !__wt_txn_visible_all(session, page->modify->rec_max_txn, page->modify->rec_max_timestamp)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_metatdata_with_history);
        return;
    }

    /*
     * Don't attempt eviction of internal pages with children in cache (indicated by seeing an
     * internal page that is the parent of the last page we saw).
     *
     * Also skip internal page unless we get aggressive, the tree is idle (indicated by the tree
     * being skipped for walks), or we are in eviction debug mode. The goal here is that if trees
     * become completely idle, we eventually push them out of cache completely.
     */
    if (!FLD_ISSET(conn->debug.flags, WT_CONN_DEBUG_EVICT_AGGRESSIVE_MODE) &&
      F_ISSET(ref, WT_REF_FLAG_INTERNAL)) {
        if (page == last_parent) {
            WT_STAT_CONN_INCR(session, eviction_server_skip_intl_page_with_active_child);
            return;
        }
        if (__wt_atomic_load_uint32_relaxed(&btree->evict_walk_period) == 0 &&
          !__wt_evict_aggressive(session)) {
            WT_STAT_CONN_INCR(session, eviction_server_skip_intl_page_non_aggressive);
            return;
        }
    }

    /*
     * Skip while the prune timestamp is stalled for leaf pages, one that never advances floods the
     * queue and pins the eviction server on this tree forever.
     */
    if (modified && F_ISSET(ref, WT_REF_FLAG_LEAF) && F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT) &&
      __wti_evict_prune_ts_unmoved(session, page)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_pages_prune_timestamp_not_move);
        return;
    }

    /*
     * Under precise checkpoints, avoid repeatedly queuing a restored leaf page when neither the
     * pinned stable timestamp nor the oldest transaction ID has advanced, even during aggressive
     * eviction.
     */
    if (modified && F_ISSET(ref, WT_REF_FLAG_LEAF) && F_ISSET(conn, WT_CONN_PRECISE_CHECKPOINT) &&
      !F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT) &&
      __wti_evict_restored_page_unchanged(session, page)) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_pages_restored_unchanged);
        return;
    }

    /* Evaluate dirty page candidacy, when eviction is not aggressive. */
    if (!__wt_evict_aggressive(session) && modified && __evict_skip_dirty_candidate(session, page))
        return;

    /*
     * An outdated-disagg page that is not clean-evictable is ignored for queuing. Unlike ordinary
     * pages, whose content remains readable from storage after eviction, this page's content cannot
     * be reproduced once discarded: it belongs to an outdated checkpoint that shared storage no
     * longer serves. A reader positioned elsewhere on this tree may still navigate back to it, so
     * any reader on the tree, not just one holding this page, must be treated as blocking eviction;
     * that tree-wide state is tracked by session_inuse rather than this page's own hazard pointer.
     * The walk itself holds one session_inuse reference on the tree it is currently visiting, so a
     * genuine external reader shows up as a count greater than one.
     */
    if (__wt_btree_is_outdated_disagg(session) && !__wt_page_evict_clean(page) &&
      __wt_atomic_load_int32_relaxed(&session->dhandle->session_inuse) > 1) {
        WT_STAT_CONN_INCR(session, eviction_server_skip_stale_disagg_pages);
        return;
    }

fast:
    /* If the page can't be evicted, give up. */
    if (!__wt_page_can_evict(session, ref, NULL))
        return;

    WT_ASSERT(session, evict_entry->ref == NULL);
    if (!__wti_evict_push_candidate(session, queue, evict_entry, ref))
        return;

    *queuedp = true;
    __wt_verbose_debug2(session, WT_VERB_EVICTION, "walk select: %p, size %" WT_SIZET_FMT,
      (void *)page, __wt_atomic_load_size_relaxed(&page->memory_footprint));

    return;
}

/*
 * __evict_walk_tree --
 *     Get a few page eviction candidates from a single underlying file.
 */
static int
__evict_walk_tree(WT_SESSION_IMPL *session, WTI_EVICT_QUEUE *queue, u_int max_entries, u_int *slotp)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_EVICT *evict;
    WTI_EVICT_ENTRY *end, *evict_entry, *start;
    WT_PAGE *last_parent, *page;
    WT_REF *ref;
    WT_TXN *txn;
    uint64_t internal_pages_already_queued, internal_pages_queued, internal_pages_seen;
    uint64_t min_pages, pages_already_queued, pages_queued, pages_seen, refs_walked;
    uint64_t pages_seen_clean, pages_seen_dirty, pages_seen_updates;
    uint64_t root_pages_skipped;
    uint32_t evict_walk_period, target_pages, walk_flags;
    int restarts;
    bool give_up, queued, urgent_queued;

    conn = S2C(session);
    btree = S2BT(session);
    evict = conn->evict;
    last_parent = NULL;
    restarts = 0;
    give_up = urgent_queued = false;
    txn = session->txn;

    WT_ASSERT_SPINLOCK_OWNED(session, &evict->evict_walk_lock);

    start = queue->evict_queue + *slotp;
    target_pages = __evict_get_target_pages(session, max_entries, *slotp);

    /* If we don't want any pages from this tree, move on. */
    if (target_pages == 0)
        return (0);

    end = start + target_pages;

    min_pages = __evict_get_min_pages(session, target_pages);

    WT_RET_NOTFOUND_OK(__evict_walk_prepare(session, &walk_flags));

    /*
     * Get some more eviction candidate pages, starting at the last saved point. Clear the saved
     * point immediately, we assert when discarding pages we're not discarding an eviction point, so
     * this clear must be complete before the page is released.
     */
    ref = __wt_atomic_load_ptr_relaxed(&btree->evict_ref);
    __wt_atomic_store_ptr_relaxed(&btree->evict_ref, NULL);
    /* Clear the saved position just in case we never put it back. */
    __wt_evict_clear_npos(btree);

    /*
     * Get the snapshot for the eviction server when we want to evict dirty content under cache
     * pressure. This snapshot is used to check for the visibility of the last modified transaction
     * id on the page.
     */
    if (F_ISSET(evict, WT_EVICT_CACHE_DIRTY_HARD | WT_EVICT_CACHE_UPDATES_HARD))
        __wt_txn_bump_snapshot(session);

    /*
     * !!! Take care terminating this loop.
     *
     * Don't make an extra call to __wt_tree_walk after we hit the end of a
     * tree: that will leave a page pinned, which may prevent any work from
     * being done.
     *
     * Once we hit the page limit, do one more step through the walk in
     * case we are appending and only the last page in the file is live.
     */
    internal_pages_already_queued = internal_pages_queued = internal_pages_seen = 0;
    pages_seen_clean = pages_seen_dirty = pages_seen_updates = 0;
    root_pages_skipped = 0;
    for (evict_entry = start, pages_already_queued = pages_queued = pages_seen = refs_walked = 0;
      evict_entry < end && (ret == 0 || ret == WT_NOTFOUND);
      last_parent = ref == NULL ? NULL : (WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home),
        ret = __wt_tree_walk_count(session, &ref, &refs_walked, walk_flags)) {

        if ((give_up = __evict_should_give_up_walk(
               session, pages_seen, pages_queued, min_pages, target_pages)))
            break;

        if (ref == NULL) {
            ++btree->evict_walk_ends;
            WT_STAT_CONN_INCR(session, eviction_walks_ended);

            if (++restarts == 2) {
                WT_STAT_CONN_INCR(session, eviction_walks_stopped);
                break;
            }
            WT_STAT_CONN_INCR(session, eviction_walks_started);
            continue;
        }

        ++pages_seen;

        /* Ignore root pages entirely. */
        if (__wt_ref_is_root(ref)) {
            ++root_pages_skipped;
            continue;
        }

        page = ref->page;

        /*
         * Update the maximum evict pass generation gap seen at time of eviction. This helps track
         * how long it's been since a page was last queued for eviction. We need to update the
         * statistic here during the walk and not at __evict_page because the evict_pass_gen is
         * reset here.
         */
        if (page->evict_pass_gen == 0) {
            const uint64_t gen_gap =
              __wt_atomic_load_uint64_relaxed(&evict->evict_pass_gen) - page->cache_create_gen;
            __wt_atomic_stats_max_uint64(&evict->evict_max_unvisited_gen_gap, gen_gap);
            __wt_atomic_stats_max_uint64(
              &evict->evict_max_unvisited_gen_gap_per_checkpoint, gen_gap);
        } else {
            const uint64_t gen_gap =
              __wt_atomic_load_uint64_relaxed(&evict->evict_pass_gen) - page->evict_pass_gen;
            __wt_atomic_stats_max_uint64(&evict->evict_max_visited_gen_gap, gen_gap);
            __wt_atomic_stats_max_uint64(&evict->evict_max_visited_gen_gap_per_checkpoint, gen_gap);
        }

        page->evict_pass_gen = __wt_atomic_load_uint64_relaxed(&evict->evict_pass_gen);

        if (__wt_page_is_modified(page))
            ++pages_seen_dirty;
        else
            ++pages_seen_clean;

        if (__evict_page_updates_candidate(page))
            ++pages_seen_updates;

        /* Count internal pages seen. */
        if (F_ISSET(ref, WT_REF_FLAG_INTERNAL))
            internal_pages_seen++;

        /* Use the EVICT_LRU flag to avoid putting pages onto the list multiple times. */
        if (F_ISSET_ATOMIC_16(page, WT_PAGE_EVICT_LRU)) {
            pages_already_queued++;
            if (F_ISSET(ref, WT_REF_FLAG_INTERNAL))
                internal_pages_already_queued++;
            continue;
        }

        /* update number of attempts this page has been evicted */
        ++page->evict_queue_attempts;
        __wt_atomic_stats_max_uint16(
          &evict->evict_max_eviction_queue_attempts, page->evict_queue_attempts);

        __evict_try_queue_page(
          session, queue, ref, last_parent, evict_entry, &urgent_queued, &queued);
        if (queued) {
            ++evict_entry;
            ++pages_queued;
            ++btree->evict_walk_progress;

            /* Count internal pages queued. */
            if (F_ISSET(ref, WT_REF_FLAG_INTERNAL))
                internal_pages_queued++;
        }
    }
    if (F_ISSET(txn, WT_TXN_HAS_SNAPSHOT))
        __wt_txn_release_snapshot(session);
    WT_RET_NOTFOUND_OK(ret);

    *slotp += (u_int)(evict_entry - start);
    WT_STAT_CONN_INCRV(session, eviction_pages_ordinary_queued, (u_int)(evict_entry - start));

    __wt_verbose_debug2(session, WT_VERB_EVICTION,
      "%s walk: target %" PRIu32 ", seen %" PRIu64 ", queued %" PRIu64, session->dhandle->name,
      target_pages, pages_seen, pages_queued);

    /*
     * A walk that only happened because the tree dominates the cache and queued nothing is the cost
     * of that override, so track it separately.
     */
    if (btree->evict_walk_dominating && pages_queued == 0)
        WT_STAT_CONN_INCR(session, eviction_server_walk_dominating_cache_unproductive);

    /* Count walks that queued nothing for a one-page target. */
    if (target_pages == 1 && pages_queued == 0)
        WT_STAT_CONN_INCR(session, eviction_server_walk_one_page_target_unproductive);

    /*
     * If we couldn't find the number of pages we were looking for, skip the tree next time. Round
     * the half up so that a walk that queued nothing still misses a one-page target.
     */
    evict_walk_period = __wt_atomic_load_uint32_relaxed(&btree->evict_walk_period);
    if (pages_queued < ((uint64_t)target_pages + 1) / 2 && !urgent_queued)
        __wt_atomic_store_uint32_relaxed(&btree->evict_walk_period,
          WT_MIN(WT_MAX(1, 2 * evict_walk_period), WTI_EVICT_WALK_PERIOD_MAX));
    else if (pages_queued == target_pages) {
        __wt_atomic_store_uint32_relaxed(&btree->evict_walk_period, 0);
        /*
         * If there's a chance the Btree was fully evicted, update the evicted flag in the handle.
         */
        if (__wt_btree_bytes_evictable(session) == 0)
            FLD_SET(session->dhandle->advisory_flags, WT_DHANDLE_ADVISORY_EVICTED);
    } else if (evict_walk_period > 0)
        __wt_atomic_store_uint32_relaxed(&btree->evict_walk_period, evict_walk_period / 2);

    /*
     * Give up the walk occasionally.
     *
     * If we happen to end up on the root page or a page requiring urgent eviction, clear it. We
     * have to track hazard pointers, and the root page complicates that calculation.
     *
     * Likewise if we found no new candidates during the walk: there is no point keeping a page
     * pinned, since it may be the only candidate in an idle tree.
     *
     * If we land on a page requiring forced eviction, or that isn't an ordinary in-memory page,
     * move until we find an ordinary page: we should not prevent exclusive access to the page until
     * the next walk.
     */
    if (ref != NULL) {
        if (__wt_ref_is_root(ref) || evict_entry == start || give_up ||
          __wt_atomic_load_size_relaxed(&ref->page->memory_footprint) >= btree->splitmempage) {
            if (restarts == 0)
                WT_STAT_CONN_INCR(session, eviction_walks_abandoned);
            WT_RET(__wt_page_release(evict->walk_session, ref, walk_flags));
            ref = NULL;
        } else {
            while (ref != NULL &&
              (WT_REF_GET_STATE(ref) != WT_REF_MEM ||
                __wti_evict_readgen_is_soon_or_wont_need(&ref->page->read_gen)))
                WT_RET_NOTFOUND_OK(__wt_tree_walk_count(session, &ref, &refs_walked, walk_flags));

            /* The root holds no hazard pointer, so never save it as the walk point. */
            if (ref != NULL && __wt_ref_is_root(ref))
                ref = NULL;
        }
        /*
         * The current ref is obtained from tree walk and is protected by a hazard pointer, so there
         * is no concurrency conflict with __wt_ref_out reading evict_ref in the eviction process.
         * Using atomic store here is for code consistency with other accesses to btree->evict_ref.
         */
        __wt_atomic_store_ptr_relaxed(&btree->evict_ref, ref);
        if (evict->use_npos_in_pass)
            WT_TRET(__evict_clear_walk(session, false));
    }

    WT_STAT_CONN_INCRV(session, eviction_walk, refs_walked);
    WT_STAT_CONN_DSRC_INCRV(session, cache_eviction_pages_seen, pages_seen);
    WT_STAT_CONN_INCRV(session, eviction_pages_already_queued, pages_already_queued);
    WT_STAT_CONN_INCRV(session, eviction_internal_pages_seen, internal_pages_seen);
    WT_STAT_CONN_INCRV(
      session, eviction_internal_pages_already_queued, internal_pages_already_queued);
    WT_STAT_CONN_INCRV(session, eviction_internal_pages_queued, internal_pages_queued);
    WT_STAT_CONN_DSRC_INCR(session, eviction_walk_passes);
    WT_STAT_CONN_INCRV(session, eviction_root_pages_skipped, root_pages_skipped);
    WT_STAT_CONN_DSRC_INCRV(session, cache_eviction_pages_seen_clean, pages_seen_clean);
    WT_STAT_CONN_DSRC_INCRV(session, cache_eviction_pages_seen_dirty, pages_seen_dirty);
    WT_STAT_CONN_DSRC_INCRV(session, cache_eviction_pages_seen_updates, pages_seen_updates);
    return (0);
}
