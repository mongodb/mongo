/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#pragma once

/*
 * __wt_btree_disable_bulk --
 *     Disable bulk loads into a tree.
 */
static WT_INLINE void
__wt_btree_disable_bulk(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;

    btree = S2BT(session);

    /*
     * Once a tree is no longer empty, eviction should pay attention to it, and it's no longer
     * possible to bulk-load into it.
     */
    if (!__wt_atomic_load_uint8_relaxed(&btree->original))
        return;

    /*
     * We use a compare-and-swap here to avoid races among the first inserts into a tree. Eviction
     * is disabled when an empty tree is opened, and it must only be enabled once.
     */
    if (__wt_atomic_cas_uint8_relaxed(&btree->original, 1, 0)) {
        /* A cache-resident tree keeps the eviction-disable reference taken at open. */
        if (F_ISSET(btree, WT_BTREE_NO_EVICT))
            return;
        btree->evict_disabled_open = false;
        __wt_evict_file_exclusive_off(session);
    }
}

/*
 * __wt_btree_dhandle_is_outdated_disagg --
 *     Return whether a btree belongs to an outdated disaggregated generation. The handle is passed
 *     explicitly for candidates that are not the session's handle.
 */
static WT_INLINE bool
__wt_btree_dhandle_is_outdated_disagg(WT_DATA_HANDLE *dhandle, WT_BTREE *btree)
{
    return (
      F_ISSET(btree, WT_BTREE_DISAGGREGATED) && __wt_atomic_load_bool_relaxed(&dhandle->outdated));
}

/*
 * __wt_btree_eviction_enabled --
 *     Return true if page eviction is enabled for the given tree.
 */
static WT_INLINE bool
__wt_btree_eviction_enabled(WT_BTREE *btree)
{
    return (!F_ISSET(btree, WT_BTREE_NO_EVICT) &&
      __wt_atomic_load_int32_relaxed(&btree->evict_disabled) == 0);
}

/*
 * __wt_btree_is_outdated_disagg --
 *     Return whether the current btree belongs to an outdated disaggregated generation.
 */
static WT_INLINE bool
__wt_btree_is_outdated_disagg(WT_SESSION_IMPL *session)
{
    return (__wt_btree_dhandle_is_outdated_disagg(session->dhandle, S2BT(session)));
}

/*
 * __wt_page_is_empty --
 *     Return if the page is empty.
 */
static WT_INLINE bool
__wt_page_is_empty(WT_PAGE *page)
{
    /*
     * Be cautious modifying this function: it's reading fields set by checkpoint reconciliation,
     * and we're not blocking checkpoints (although we must block eviction as it might clear and
     * free these structures).
     */
    return (page->modify != NULL && page->modify->rec_result == WT_PM_REC_EMPTY);
}

/*
 * __wt_evict_page_soon_check --
 *     Check whether the page should be evicted urgently.
 */
static WT_INLINE bool
__wt_evict_page_soon_check(WT_SESSION_IMPL *session, WT_REF *ref, bool *inmem_split)
{
    WT_BTREE *btree;
    WT_PAGE *page;

    btree = S2BT(session);
    page = ref->page;

    /*
     * Attempt to evict pages with the special "oldest" read generation. This is set for pages that
     * grow larger than the configured memory_page_max setting, when we see many deleted items, and
     * when we are attempting to scan without trashing the cache.
     *
     * Checkpoint should not queue pages for urgent eviction if they require dirty eviction: there
     * is a special exemption that allows checkpoint to evict dirty pages in a tree that is being
     * checkpointed, and no other thread can help with that. Checkpoints don't rely on this code for
     * dirty eviction: that is handled explicitly in __wt_sync_file.
     */
    if (__wt_evict_page_is_soon_or_wont_need(page) && __wt_btree_eviction_enabled(btree) &&
      __wt_page_can_evict(session, ref, inmem_split) &&
      (!WT_SESSION_IS_CHECKPOINT(session) || __wt_page_evict_clean(page) ||
        __wt_page_evict_swap(page)))
        return (true);
    return (false);
}

/*
 * __wt_page_dirty_and_evict_soon --
 *     Mark a page dirty and set it to be evicted as soon as possible.
 */
static WT_INLINE int
__wt_page_dirty_and_evict_soon(WT_SESSION_IMPL *session, WT_REF *ref)
{
    WT_RET(__wt_page_modify_init(session, ref->page));
    __wt_page_modify_set(session, ref->page);
    __wt_evict_page_soon(session, ref);

    return (0);
}

/*
 * __wt_page_evict_clean --
 *     Return if the page can be evicted without dirtying the tree.
 */
static WT_INLINE bool
__wt_page_evict_clean(WT_PAGE *page)
{
    /*
     * Be cautious modifying this function: it's reading fields set by checkpoint reconciliation,
     * and we're not blocking checkpoints (although we must block eviction as it might clear and
     * free these structures).
     */
    return (
      page->modify == NULL || (!__wt_page_is_modified(page) && page->modify->rec_result == 0));
}

/*
 * __wt_page_evict_swap --
 *     Check whether a page is clean with a retained reconciliation image that eviction can swap
 *     into place as a clean in-memory image.
 */
static WT_INLINE bool
__wt_page_evict_swap(WT_PAGE *page)
{
    WT_PAGE_MODIFY *mod;

    /*
     * The disk image shares a union with the multi-block array, so the reconciliation result has to
     * be checked before the image pointer is read.
     */
    return (!WT_PAGE_IS_INTERNAL(page) && (mod = page->modify) != NULL &&
      !__wt_page_is_modified(page) && mod->rec_result == WT_PM_REC_REPLACE &&
      mod->mod_disk_image != NULL);
}

/*
 * __wt_page_is_modified --
 *     Return if the page is dirty.
 */
static WT_INLINE bool
__wt_page_is_modified(WT_PAGE *page)
{
    /*
     * Be cautious modifying this function: it's reading fields set by checkpoint reconciliation,
     * and we're not blocking checkpoints (although we must block eviction as it might clear and
     * free these structures).
     *
     * Without the stronger acquire used here, the reads might be from an earlier reconciliation
     * that don't reflect the current clean in-memory state.
     */
    return (page->modify != NULL &&
      __wt_atomic_load_uint32_acquire(&page->modify->page_state) != WT_PAGE_CLEAN);
}

/*
 * __wt_page_is_reconciling --
 *     Return if the page is being reconciled.
 */
static WT_INLINE bool
__wt_page_is_reconciling(WT_PAGE *page)
{
    /*
     * Be cautious modifying this function: it's reading fields set by checkpoint reconciliation,
     * and we're not blocking checkpoints (although we must block eviction as it might clear and
     * free these structures).
     */
    return (page->modify != NULL && F_ISSET(page->modify, WT_PAGE_MODIFY_RECONCILING));
}

/*
 * __wt_btree_block_free --
 *     Helper function to free a block from the current tree.
 */
static WT_INLINE int
__wt_btree_block_free(WT_SESSION_IMPL *session, const uint8_t *addr, size_t addr_size)
{
    WT_BM *bm;
    WT_BTREE *btree;

    /*
     * During salvage, reconciliation frees overflow blocks that need special tracking to avoid
     * double frees. Intercept here rather than overriding the block manager's function pointer as
     * the previous implementation did.
     */
    if (session->salvage_track != NULL)
        return (__wt_slvg_reconcile_free(session, addr, addr_size));

    btree = S2BT(session);
    bm = btree->bm;

    return (bm->free(bm, session, addr, addr_size, false));
}

/*
 * __wt_btree_block_free_root --
 *     Helper function to free a checkpoint's root page from the current tree.
 */
static WT_INLINE int
__wt_btree_block_free_root(WT_SESSION_IMPL *session, const uint8_t *addr, size_t addr_size)
{
    WT_BM *bm;

    bm = S2BT(session)->bm;
    return (bm->free(bm, session, addr, addr_size, true));
}

/*
 * __wt_btree_bytes_inuse --
 *     Return the number of bytes in use.
 */
static WT_INLINE uint64_t
__wt_btree_bytes_inuse(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    btree = S2BT(session);
    cache = S2C(session)->cache;

    return (
      __wt_cache_bytes_plus_overhead(cache, __wt_atomic_load_uint64_relaxed(&btree->bytes_inmem)));
}

/*
 * __wt_btree_bytes_evictable --
 *     Return the number of bytes that can be evicted (i.e. bytes apart from the pinned root page).
 */
static WT_INLINE uint64_t
__wt_btree_bytes_evictable(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    WT_PAGE *root_page;
    uint64_t bytes_inmem, bytes_root;
    uint64_t evictable_bytes;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    root_page = btree->root.page;

    bytes_inmem = __wt_atomic_load_uint64_relaxed(&btree->bytes_inmem);
    bytes_root =
      root_page == NULL ? 0 : __wt_atomic_load_size_relaxed(&root_page->memory_footprint);
    evictable_bytes = bytes_inmem - bytes_root;

    return (bytes_inmem <= bytes_root ? 0 : __wt_cache_bytes_plus_overhead(cache, evictable_bytes));
}

/*
 * __wt_btree_dirty_inuse --
 *     Return the number of dirty bytes in use.
 */
static WT_INLINE uint64_t
__wt_btree_dirty_inuse(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    uint64_t dirty_inuse;

    btree = S2BT(session);
    cache = S2C(session)->cache;

    dirty_inuse = __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_intl) +
      __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_leaf);
    return (__wt_cache_bytes_plus_overhead(cache, dirty_inuse));
}

/*
 * __wt_btree_dirty_intl_inuse --
 *     Return the number of bytes in use by dirty internal pages.
 */
static WT_INLINE uint64_t
__wt_btree_dirty_intl_inuse(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    btree = S2BT(session);
    cache = S2C(session)->cache;

    return (__wt_cache_bytes_plus_overhead(
      cache, __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_intl)));
}

/*
 * __wt_btree_dirty_leaf_inuse --
 *     Return the number of bytes in use by dirty leaf pages.
 */
static WT_INLINE uint64_t
__wt_btree_dirty_leaf_inuse(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    btree = S2BT(session);
    cache = S2C(session)->cache;

    return (__wt_cache_bytes_plus_overhead(
      cache, __wt_atomic_load_uint64_relaxed(&btree->bytes_dirty_leaf)));
}

/*
 * __wt_btree_bytes_updates --
 *     Return the number of bytes used by updates on pages.
 */
static WT_INLINE uint64_t
__wt_btree_bytes_updates(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    btree = S2BT(session);
    cache = S2C(session)->cache;

    return (__wt_cache_bytes_plus_overhead(
      cache, __wt_atomic_load_uint64_relaxed(&btree->bytes_updates)));
}

/*
 * __wt_btree_shared --
 *     Given a tree's URI and config, determine whether it's shared.
 */
static WT_INLINE int
__wt_btree_shared(WT_SESSION_IMPL *session, const char *uri, const char **bt_cfg, bool *shared)
{
    WT_CONFIG_ITEM cval;

    WT_ASSERT(session, shared != NULL);
    *shared = false;

    WT_RET(__wt_config_gets(session, bt_cfg, "block_manager", &cval));
    /* FIXME-WT-18866: Drop the name check once no database has legacy entries. */
    *shared = WT_URI_IS_STABLE(uri) || WT_CONFIG_LIT_MATCH("disagg", cval);

    /* Ingest btrees must never be shared. */
    WT_ASSERT_ALWAYS(
      session, !(*shared && WT_URI_IS_INGEST(uri)), "Ingest btree incorrectly created as shared.");

    return (0);
}

/*
 * __wt_btree_entry_is_shared --
 *     Whether a file's metadata entry describes a shared tree. Entries written by earlier versions
 *     carry no block_manager setting and are recognized by their name.
 */
static WT_INLINE bool
__wt_btree_entry_is_shared(WT_SESSION_IMPL *session, const char *uri, const char *config)
{
    WT_CONFIG_ITEM cval;

    /* FIXME-WT-18866: Drop the name check once no database has legacy entries. */
    return (WT_URI_IS_STABLE(uri) ||
      (__wt_config_getones(session, config, "block_manager", &cval) == 0 &&
        WT_CONFIG_LIT_MATCH("disagg", cval)));
}

/*
 * __btree_name_split --
 *     Break a checkpoint-view name at the given slash into its base name, in a returned buffer, and
 *     the checkpoint id string.
 */
static WT_INLINE int
__btree_name_split(WT_SESSION_IMPL *session, const char *slash, const char **namep,
  const char **checkpointp, WT_ITEM **name_bufp)
{
    WT_DECL_RET;
    WT_ITEM *name_buf;

    WT_RET(__wt_scr_alloc(session, 0, name_bufp));
    name_buf = *name_bufp;
    WT_ERR(__wt_buf_fmt(session, name_buf, "%.*s", (int)(slash - *namep), *namep));

    *namep = (const char *)name_buf->data;
    if (checkpointp != NULL)
        *checkpointp = slash + 1;
    return (0);

err:
    __wt_scr_free(session, name_bufp);
    return (ret);
}

/*
 * __wt_dhandle_shared_btree_kind --
 *     Classify a tree from its handle flags alone. This never accesses the metadata, so it is safe
 *     on hot paths such as eviction and sweep. A checkpoint view is reported from the time the
 *     handle's configuration is set, but a live shared btree only once its handle is open, because
 *     that is when the btree flag is set; before that it reads as not shared.
 */
static WT_INLINE WT_SHARED_BTREE_KIND
__wt_dhandle_shared_btree_kind(WT_DATA_HANDLE *dhandle)
{
    if (F_ISSET(dhandle, WT_DHANDLE_SHARED_BTREE_CHECKPOINT))
        return (WT_SHARED_BTREE_CHECKPOINT);
    if (WT_DHANDLE_BTREE(dhandle) && F_ISSET(dhandle, WT_DHANDLE_OPEN) &&
      F_ISSET((WT_BTREE *)dhandle->handle, WT_BTREE_DISAGGREGATED))
        return (WT_SHARED_BTREE_LIVE);
    return (WT_SHARED_BTREE_NONE);
}

/*
 * __wt_name_shared_btree_kind --
 *     Classify a tree from its name when no open handle is available. This can search the metadata,
 *     so it is meant for open-time and metadata-only callers: use __wt_dhandle_shared_btree_kind
 *     where a handle is open or the path is performance-sensitive.
 */
static WT_INLINE int
__wt_name_shared_btree_kind(WT_SESSION_IMPL *session, const char *name, WT_SHARED_BTREE_KIND *kindp)
{
    WT_DECL_ITEM(base);
    WT_DECL_RET;
    char *config;
    const char *slash;
    bool shared;

    *kindp = WT_SHARED_BTREE_NONE;
    config = NULL;

    if (!WT_PREFIX_MATCH(name, "file:"))
        return (0);

    /* A slash can also be part of a local file's path: only a shared base has a checkpoint id. */
    slash = strrchr(name, '/');

    /* FIXME-WT-18866: Drop the name check once no database has legacy entries. */
    shared = WT_URI_IS_STABLE(name);
    if (!shared) {
        WT_RET(__wt_scr_alloc(session, 0, &base));
        WT_ERR(__wt_buf_fmt(
          session, base, "%.*s", slash == NULL ? (int)strlen(name) : (int)(slash - name), name));
        WT_ERR_NOTFOUND_OK(__wt_metadata_search(session, (const char *)base->data, &config), true);
        if (ret == WT_NOTFOUND)
            ret = 0;
        else
            shared = __wt_btree_entry_is_shared(session, (const char *)base->data, config);
    }

    if (shared)
        *kindp = slash == NULL ? WT_SHARED_BTREE_LIVE : WT_SHARED_BTREE_CHECKPOINT;

err:
    __wt_free(session, config);
    __wt_scr_free(session, &base);
    return (ret);
}

/*
 * __wt_dhandle_shared_base_name --
 *     Break the session's open handle name down into its base name and checkpoint id string. The
 *     handle already knows whether its name carries a checkpoint id.
 */
static WT_INLINE int
__wt_dhandle_shared_base_name(
  WT_SESSION_IMPL *session, const char **namep, const char **checkpointp, WT_ITEM **name_bufp)
{
    const char *slash;

    if (__wt_dhandle_shared_btree_kind(session->dhandle) != WT_SHARED_BTREE_CHECKPOINT)
        return (0);

    slash = strrchr(*namep, '/');
    WT_ASSERT(session, slash != NULL);
    return (__btree_name_split(session, slash, namep, checkpointp, name_bufp));
}

/*
 * __wt_btree_shared_base_name --
 *     Given a tree's URI, break it down into its base name, in a returned buffer, and the
 *     checkpoint id string.
 */
static WT_INLINE int
__wt_btree_shared_base_name(
  WT_SESSION_IMPL *session, const char **namep, const char **checkpointp, WT_ITEM **name_bufp)
{
    WT_SHARED_BTREE_KIND kind;
    const char *slash;

    if (!WT_PREFIX_MATCH(*namep, "file:") || (slash = strrchr(*namep, '/')) == NULL)
        return (0);

    WT_RET(__wt_name_shared_btree_kind(session, *namep, &kind));
    if (kind != WT_SHARED_BTREE_CHECKPOINT)
        return (0);
    return (__btree_name_split(session, slash, namep, checkpointp, name_bufp));
}

/*
 * __wt_btree_name_is_shared_checkpoint --
 *     Whether a name is a checkpoint view of a shared tree.
 */
static WT_INLINE int
__wt_btree_name_is_shared_checkpoint(WT_SESSION_IMPL *session, const char *uri, bool *resultp)
{
    WT_SHARED_BTREE_KIND kind;

    *resultp = false;
    if (!WT_PREFIX_MATCH(uri, "file:") || strrchr(uri, '/') == NULL)
        return (0);

    WT_RET(__wt_name_shared_btree_kind(session, uri, &kind));
    *resultp = kind == WT_SHARED_BTREE_CHECKPOINT;
    return (0);
}

/*
 * __wt_cache_page_inmem_incr --
 *     Increment a page's memory footprint in the cache.
 */
static WT_INLINE void
__wt_cache_page_inmem_incr(WT_SESSION_IMPL *session, WT_PAGE *page, size_t size, bool new_update)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    WT_ASSERT(session, size < WT_EXABYTE);
    btree = S2BT(session);
    cache = S2C(session)->cache;

    if (size == 0)
        return;

    bool is_disagg = __wt_conn_is_disagg(session);

    WT_CACHE_INCR(is_disagg, btree, cache, bytes_inmem, size);
    uint64_t tree_inmem = __wt_atomic_add_uint64_relaxed(&btree->bytes_inmem, size);
    if (tree_inmem >=
      __wt_atomic_load_uint64_relaxed(&btree->cache_top_recheck_at[WT_CACHE_TOP_INMEM]))
        __wt_cache_top_track(session, btree, WT_CACHE_TOP_INMEM, tree_inmem);
    if (WT_PAGE_IS_INTERNAL(page)) {
        WT_CACHE_INCR(is_disagg, btree, cache, bytes_internal, size);
        (void)__wt_atomic_add_uint64_relaxed(&btree->bytes_internal, size);
    }
    (void)__wt_atomic_add_size_relaxed(&page->memory_footprint, size);

    if (__wt_tsan_suppress_load_wt_page_modify_ptr(&page->modify) != NULL) {
        __txn_incr_bytes_dirty(session, size, new_update);
        if (!WT_PAGE_IS_INTERNAL(page)) {
            WT_CACHE_INCR(is_disagg, btree, cache, bytes_updates, size);
            uint64_t tree_updates = __wt_atomic_add_uint64_relaxed(&btree->bytes_updates, size);
            if (tree_updates >=
              __wt_atomic_load_uint64_relaxed(&btree->cache_top_recheck_at[WT_CACHE_TOP_UPDATES]))
                __wt_cache_top_track(session, btree, WT_CACHE_TOP_UPDATES, tree_updates);
            (void)__wt_atomic_add_uint64_relaxed(&page->modify->bytes_updates, size);
        }
        if (__wt_page_is_modified(page)) {
            if (WT_PAGE_IS_INTERNAL(page)) {
                WT_CACHE_INCR(is_disagg, btree, cache, bytes_dirty_intl, size);
                (void)__wt_atomic_add_uint64_relaxed(&btree->bytes_dirty_intl, size);
            } else {
                WT_CACHE_INCR(is_disagg, btree, cache, bytes_dirty_leaf, size);
                uint64_t tree_dirty =
                  __wt_atomic_add_uint64_relaxed(&btree->bytes_dirty_leaf, size);
                if (tree_dirty >=
                  __wt_atomic_load_uint64_relaxed(&btree->cache_top_recheck_at[WT_CACHE_TOP_DIRTY]))
                    __wt_cache_top_track(session, btree, WT_CACHE_TOP_DIRTY, tree_dirty);
            }
            (void)__wt_atomic_add_uint64_relaxed(&page->modify->bytes_dirty, size);
        }
    }
}

/*
 * __wt_cache_page_footprint_incr --
 *     Add memory to a leaf page's footprint in the cache. The dirty and updates totals are left
 *     alone.
 */
static WT_INLINE void
__wt_cache_page_footprint_incr(WT_SESSION_IMPL *session, WT_PAGE *page, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    /* Callers reach this with nothing to move when the page has no retained image. */
    if (size == 0)
        return;

    WT_ASSERT(session, !WT_PAGE_IS_INTERNAL(page) && size < WT_EXABYTE);

    btree = S2BT(session);
    cache = S2C(session)->cache;

    WT_CACHE_INCR(__wt_conn_is_disagg(session), btree, cache, bytes_inmem, size);
    (void)__wt_atomic_add_uint64_relaxed(&btree->bytes_inmem, size);
    (void)__wt_atomic_add_size_relaxed(&page->memory_footprint, size);
}

/*
 * __wt_cache_decr_check_size --
 *     Decrement a size_t cache value and check for underflow.
 */
static WT_INLINE void
__wt_cache_decr_check_size(WT_SESSION_IMPL *session, size_t *vp, size_t v, const char *fld)
{
    if (v == 0 || __wt_atomic_sub_size_relaxed(vp, v) < WT_EXABYTE)
        return;

    /*
     * It's a bug if this accounting underflowed but allow the application to proceed - the
     * consequence is we use more cache than configured.
     */
    __wt_atomic_store_size_relaxed(vp, 0);
    __wt_errx(session, "%s went negative with decrement of %" WT_SIZET_FMT, fld, v);

#ifdef HAVE_DIAGNOSTIC
    __wt_abort(session);
#endif
}

/*
 * __wt_cache_decr_check_uint64 --
 *     Decrement a uint64_t cache value and check for underflow.
 */
static WT_INLINE void
__wt_cache_decr_check_uint64(WT_SESSION_IMPL *session, uint64_t *vp, uint64_t v, const char *fld)
{
    uint64_t orig;

    orig = __wt_atomic_load_uint64_relaxed(vp);

    if (v == 0 || __wt_atomic_sub_uint64_relaxed(vp, v) < WT_EXABYTE)
        return;

    /*
     * It's a bug if this accounting underflowed but allow the application to proceed - the
     * consequence is we use more cache than configured.
     */
    __wt_atomic_store_uint64_relaxed(vp, 0);
    __wt_errx(
      session, "%s was %" PRIu64 ", went negative with decrement of %" PRIu64, fld, orig, v);

#ifdef HAVE_DIAGNOSTIC
    __wt_abort(session);
#endif
}

/* !!!
 * __wt_cache_page_bytes_decr --
 *     Decrement the in-memory byte count for the cache, B-tree, and page to reflect the eviction
 *     of a page.
 *
 *     It is called once each time a page is evicted from memory.
 *
 *     Input parameter:
 *       `page`: The page being evicted, for which byte counts are decremented.
 */
static WT_INLINE void
__wt_cache_page_bytes_decr(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    WT_PAGE_MODIFY *modify;
    uint64_t btree_footprint, memory_footprint;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    modify = page->modify;
    btree_footprint = memory_footprint = __wt_atomic_load_size_relaxed(&page->memory_footprint);
    is_disagg = __wt_conn_is_disagg(session);

    /*
     * For shared disk pages, page memory footprint includes disk size that is tracked by the shared
     * disk cache layer. Subtract the disk size from the drain amount, let the shared disk cache
     * layer drain the disk size on the matching last release.
     */
    if (WT_PAGE_HAS_SHARED_DSK_REF(page)) {
        WT_ASSERT(session, page->dsk != NULL);
        WT_ASSERT(session, memory_footprint >= page->dsk->mem_size);
        memory_footprint -= page->dsk->mem_size;
    }

    /* Update the bytes in-memory to reflect the eviction. */
    __wt_cache_decr_check_uint64(
      session, &btree->bytes_inmem, btree_footprint, "WT_BTREE.bytes_inmem");
    WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_inmem, memory_footprint);

    /* Update the bytes_internal value to reflect the eviction */
    if (WT_PAGE_IS_INTERNAL(page)) {
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_internal, btree_footprint, "WT_BTREE.bytes_internal");
        WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_internal, memory_footprint);
    }

    /* Update the cache's dirty-byte count. */
    if (modify != NULL && modify->bytes_dirty != 0) {
        if (WT_PAGE_IS_INTERNAL(page)) {
            __wt_cache_decr_check_uint64(
              session, &btree->bytes_dirty_intl, modify->bytes_dirty, "WT_BTREE.bytes_dirty_intl");
            WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_dirty_intl, modify->bytes_dirty);
        } else {
            __wt_cache_decr_check_uint64(
              session, &btree->bytes_dirty_leaf, modify->bytes_dirty, "WT_BTREE.bytes_dirty_leaf");
            WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_dirty_leaf, modify->bytes_dirty);
        }
    }

    /* Update the cache's updates-byte count. */
    if (modify != NULL) {
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_updates, modify->bytes_updates, "WT_BTREE.bytes_updates");
        WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_updates, modify->bytes_updates);
    }

    /* Update bytes and pages evicted. */
    (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_evict, memory_footprint);
    __wt_cache_top_flow_incr(session, btree, WT_CACHE_TOP_EVICT, memory_footprint);
    (void)__wt_atomic_add_uint64_v_relaxed(&cache->pages_evicted, 1);
    if (!WT_PAGE_IS_INTERNAL(page))
        (void)__wt_atomic_add_uint64_v_relaxed(&cache->pages_evicted_leaf, 1);
    if (is_disagg) {
        if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
            (void)__wt_atomic_add_uint64_v_relaxed(&cache->pages_evicted_ingest, 1);
        else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
            (void)__wt_atomic_add_uint64_v_relaxed(&cache->pages_evicted_stable, 1);
    }
}

/*
 * __wt_cache_scrub_image_incr --
 *     Account for a clean re-instantiation image retained in cache by checkpoint scrub.
 */
static WT_INLINE void
__wt_cache_scrub_image_incr(WT_SESSION_IMPL *session, uint32_t image_size)
{
    WT_CACHE *cache;

    cache = S2C(session)->cache;
    (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_scrub_image, (uint64_t)image_size);
    (void)__wt_atomic_add_uint64_relaxed(&cache->pages_scrub_image, 1);
}

/*
 * __wt_cache_scrub_image_decr --
 *     Release accounting for a checkpoint-scrub image no longer retained in cache, guarding from
 *     underflow.
 */
static WT_INLINE void
__wt_cache_scrub_image_decr(WT_SESSION_IMPL *session, uint32_t image_size)
{
    WT_CACHE *cache;

    cache = S2C(session)->cache;
    __wt_cache_decr_check_uint64(
      session, &cache->bytes_scrub_image, (uint64_t)image_size, "WT_CACHE.bytes_scrub_image");
    __wt_cache_decr_check_uint64(
      session, &cache->pages_scrub_image, 1, "WT_CACHE.pages_scrub_image");
}

/*
 * __wt_cache_scrub_image_budget_ok --
 *     Return true if the cache has room for another checkpoint-scrub image. Checkpoint checks this
 *     immediately before reconciling a page.
 */
static WT_INLINE bool
__wt_cache_scrub_image_budget_ok(WT_SESSION_IMPL *session)
{
    WT_CACHE *cache;
    uint64_t image_max_bytes;

    cache = S2C(session)->cache;
    image_max_bytes = (S2C(session)->cache_size / 100) *
      __wt_atomic_load_uint8_relaxed(&cache->cache_eviction_controls.checkpoint_scrub_image_max);

    return (__wt_atomic_load_uint64_relaxed(&cache->bytes_scrub_image) < image_max_bytes);
}

/*
 * __wt_page_image_discard --
 *     Free a page's retained re-instantiation image, releasing scrub accounting if it was tracked.
 *     A caller whose page stays in cache must also shrink the page's footprint by the image; a page
 *     being discarded must not, its footprint is subtracted as a whole before it is freed.
 */
static WT_INLINE void
__wt_page_image_discard(WT_SESSION_IMPL *session, WT_PAGE_MODIFY *mod)
{
    if (mod->scrub_image_bytes != 0) {
        __wt_cache_scrub_image_decr(session, mod->scrub_image_bytes);
        mod->scrub_image_bytes = 0;
    }
    __wt_free(session, mod->mod_disk_image);
}

/*
 * __wt_cache_page_byte_dirty_decr --
 *     Decrement the page's dirty byte count, guarding from underflow.
 */
static WT_INLINE void
__wt_cache_page_byte_dirty_decr(WT_SESSION_IMPL *session, WT_PAGE *page, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    size_t decr, orig;
    int i;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    decr = 0; /* [-Wconditional-uninitialized] */

    /*
     * We don't have exclusive access and there are ways of decrementing the
     * page's dirty byte count by a too-large value. For example:
     *	T1: __wt_cache_page_inmem_incr(page, size)
     *		page is clean, don't increment dirty byte count
     *	T2: mark page dirty
     *	T1: __wt_cache_page_inmem_decr(page, size)
     *		page is dirty, decrement dirty byte count
     * and, of course, the reverse where the page is dirty at the increment
     * and clean at the decrement.
     *
     * The page's dirty-byte value always reflects bytes represented in the
     * cache's dirty-byte count, decrement the page/cache as much as we can
     * without underflow. If we can't decrement the dirty byte counts after
     * few tries, give up: the cache's value will be wrong, but consistent,
     * and we'll fix it the next time this page is marked clean, or evicted.
     */
    for (i = 0; i < 5; ++i) {
        /*
         * Take care to read the dirty-byte count only once in case we're racing with updates.
         */
        WT_ACQUIRE_READ_WITH_BARRIER(orig, page->modify->bytes_dirty);
        decr = WT_MIN(size, orig);
        if (__wt_atomic_cas_uint64(&page->modify->bytes_dirty, orig, orig - decr))
            break;
    }

    if (i == 5)
        return;

    bool is_disagg = __wt_conn_is_disagg(session);

    if (WT_PAGE_IS_INTERNAL(page)) {
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_dirty_intl, decr, "WT_BTREE.bytes_dirty_intl");
        WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_dirty_intl, decr);
    } else {
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_dirty_leaf, decr, "WT_BTREE.bytes_dirty_leaf");
        WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_dirty_leaf, decr);
    }
}

/*
 * __wt_cache_page_byte_updates_decr --
 *     Decrement the page's update byte count, guarding from underflow.
 */
static WT_INLINE void
__wt_cache_page_byte_updates_decr(WT_SESSION_IMPL *session, WT_PAGE *page, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    size_t decr, orig;
    int i;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    decr = 0; /* [-Wconditional-uninitialized] */

    WT_ASSERT(session, !WT_PAGE_IS_INTERNAL(page) && page->modify != NULL);

    /* See above for why this can race. */
    for (i = 0; i < 5; ++i) {
        WT_ACQUIRE_READ_WITH_BARRIER(orig, page->modify->bytes_updates);
        decr = WT_MIN(size, orig);
        if (__wt_atomic_cas_uint64(&page->modify->bytes_updates, orig, orig - decr))
            break;
    }

    if (i == 5)
        return;

    __wt_cache_decr_check_uint64(session, &btree->bytes_updates, decr, "WT_BTREE.bytes_updates");
    WT_CACHE_DECR(session, __wt_conn_is_disagg(session), btree, cache, bytes_updates, decr);
}

/*
 * __wt_cache_page_inmem_decr --
 *     Decrement a page's memory footprint in the cache.
 */
static WT_INLINE void
__wt_cache_page_inmem_decr(WT_SESSION_IMPL *session, WT_PAGE *page, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    is_disagg = __wt_conn_is_disagg(session);

    WT_ASSERT(session, size < WT_EXABYTE);

    __wt_cache_decr_check_size(session, &page->memory_footprint, size, "WT_PAGE.memory_footprint");
    __wt_cache_decr_check_uint64(session, &btree->bytes_inmem, size, "WT_BTREE.bytes_inmem");
    WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_inmem, size);
    if (page->modify != NULL && !WT_PAGE_IS_INTERNAL(page))
        __wt_cache_page_byte_updates_decr(session, page, size);
    if (__wt_page_is_modified(page))
        __wt_cache_page_byte_dirty_decr(session, page, size);
    /* Track internal size in cache. */
    if (WT_PAGE_IS_INTERNAL(page)) {
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_internal, size, "WT_BTREE.bytes_internal");
        WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_internal, size);
    }
}

/*
 * __wt_cache_page_footprint_decr --
 *     Remove engine-owned memory from a page's footprint, reversing footprint incr.
 */
static WT_INLINE void
__wt_cache_page_footprint_decr(WT_SESSION_IMPL *session, WT_PAGE *page, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    /* Callers reach this with nothing to move when the page has no retained image. */
    if (size == 0)
        return;

    WT_ASSERT(session, !WT_PAGE_IS_INTERNAL(page) && size < WT_EXABYTE);

    btree = S2BT(session);
    cache = S2C(session)->cache;

    __wt_cache_decr_check_size(session, &page->memory_footprint, size, "WT_PAGE.memory_footprint");
    __wt_cache_decr_check_uint64(session, &btree->bytes_inmem, size, "WT_BTREE.bytes_inmem");
    WT_CACHE_DECR(session, __wt_conn_is_disagg(session), btree, cache, bytes_inmem, size);
}

/*
 * __wt_cache_dirty_incr_size --
 *     Increase the dirty cache for the size.
 */
static WT_INLINE void
__wt_cache_dirty_incr_size(WT_SESSION_IMPL *session, size_t size, bool is_internal)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    is_disagg = __wt_conn_is_disagg(session);

    if (is_internal) {
        (void)__wt_atomic_add_uint64_relaxed(&cache->pages_dirty_intl, 1);
        (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_dirty_intl, size);
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT)) {
                (void)__wt_atomic_add_uint64_relaxed(&cache->pages_dirty_intl_ingest, 1);
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_dirty_intl_ingest, size);
            } else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED)) {
                (void)__wt_atomic_add_uint64_relaxed(&cache->pages_dirty_intl_stable, 1);
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_dirty_intl_stable, size);
            }
        }
        (void)__wt_atomic_add_uint64_relaxed(&btree->bytes_dirty_intl, size);
    } else {
        (void)__wt_atomic_add_uint64_relaxed(&cache->pages_dirty_leaf, 1);
        (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_dirty_leaf, size);
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT)) {
                (void)__wt_atomic_add_uint64_relaxed(&cache->pages_dirty_leaf_ingest, 1);
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_dirty_leaf_ingest, size);
            } else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED)) {
                (void)__wt_atomic_add_uint64_relaxed(&cache->pages_dirty_leaf_stable, 1);
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_dirty_leaf_stable, size);
            }
        }
        (void)__wt_atomic_add_uint64_relaxed(&btree->bytes_dirty_leaf, size);
    }
}

/*
 * __wt_cache_dirty_decr_size --
 *     Decrease the dirty cache for the size.
 */
static WT_INLINE void
__wt_cache_dirty_decr_size(WT_SESSION_IMPL *session, size_t size, bool is_internal)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    is_disagg = __wt_conn_is_disagg(session);

    if (is_internal) {
        __wt_cache_decr_check_uint64(
          session, &cache->pages_dirty_intl, 1, "dirty internal page count");
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_dirty_intl, size, "WT_BTREE.bytes_dirty_intl");
        __wt_cache_decr_check_uint64(
          session, &cache->bytes_dirty_intl, size, "WT_CACHE.bytes_dirty_intl");
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT)) {
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_intl_ingest, 1, "dirty internal ingest page count");
                __wt_cache_decr_check_uint64(session, &cache->bytes_dirty_intl_ingest, size,
                  "WT_CACHE.bytes_dirty_intl_ingest");
            } else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED)) {
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_intl_stable, 1, "dirty internal stable page count");
                __wt_cache_decr_check_uint64(session, &cache->bytes_dirty_intl_stable, size,
                  "WT_CACHE.bytes_dirty_intl_stable");
            }
        }
    } else {
        __wt_cache_decr_check_uint64(session, &cache->pages_dirty_leaf, 1, "dirty leaf page count");
        __wt_cache_decr_check_uint64(
          session, &btree->bytes_dirty_leaf, size, "WT_BTREE.bytes_dirty_leaf");
        __wt_cache_decr_check_uint64(
          session, &cache->bytes_dirty_leaf, size, "WT_CACHE.bytes_dirty_leaf");
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT)) {
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_leaf_ingest, 1, "dirty leaf ingest page count");
                __wt_cache_decr_check_uint64(session, &cache->bytes_dirty_leaf_ingest, size,
                  "WT_CACHE.bytes_dirty_leaf_ingest");
            } else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED)) {
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_leaf_stable, 1, "dirty leaf stable page count");
                __wt_cache_decr_check_uint64(session, &cache->bytes_dirty_leaf_stable, size,
                  "WT_CACHE.bytes_dirty_leaf_stable");
            }
        }
    }
}

/*
 * __wt_cache_dirty_decr --
 *     Page switch from dirty to clean: decrement the cache dirty page/byte counts.
 */
static WT_INLINE void
__wt_cache_dirty_decr(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    WT_PAGE_MODIFY *modify;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    is_disagg = __wt_conn_is_disagg(session);

    if (WT_PAGE_IS_INTERNAL(page)) {
        __wt_cache_decr_check_uint64(
          session, &cache->pages_dirty_intl, 1, "dirty internal page count");
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_intl_ingest, 1, "dirty internal ingest page count");
            else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_intl_stable, 1, "dirty internal stable page count");
        }
    } else {
        __wt_cache_decr_check_uint64(session, &cache->pages_dirty_leaf, 1, "dirty leaf page count");
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_leaf_ingest, 1, "dirty leaf ingest page count");
            else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
                __wt_cache_decr_check_uint64(
                  session, &cache->pages_dirty_leaf_stable, 1, "dirty leaf stable page count");
        }
    }

    modify = page->modify;
    if (modify != NULL && modify->bytes_dirty != 0)
        __wt_cache_page_byte_dirty_decr(session, page, modify->bytes_dirty);
}

/*
 * __wt_cache_image_decr --
 *     Decrement an image's size in the cache.
 */
static WT_INLINE void
__wt_cache_image_decr(WT_SESSION_IMPL *session, uint8_t image_type, uint32_t image_size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    is_disagg = __wt_conn_is_disagg(session);

    if (WT_PAGE_TYPE_IS_INTERNAL(image_type)) {
        __wt_cache_decr_check_uint64(
          session, &cache->bytes_image_intl, image_size, "WT_CACHE.bytes_image");
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
                __wt_cache_decr_check_uint64(session, &cache->bytes_image_intl_ingest, image_size,
                  "WT_CACHE.bytes_intl_image_ingest");
            else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
                __wt_cache_decr_check_uint64(session, &cache->bytes_image_intl_stable, image_size,
                  "WT_CACHE.bytes_intl_image_stable");
        }
    } else {
        __wt_cache_decr_check_uint64(
          session, &cache->bytes_image_leaf, image_size, "WT_CACHE.bytes_image");
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
                __wt_cache_decr_check_uint64(session, &cache->bytes_image_leaf_ingest, image_size,
                  "WT_CACHE.bytes_leaf_image_ingest");
            else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
                __wt_cache_decr_check_uint64(session, &cache->bytes_image_leaf_stable, image_size,
                  "WT_CACHE.bytes_leaf_image_stable");
        }
    }
}

/*
 * __wt_cache_image_incr --
 *     Increment an image's size in the cache.
 */
static WT_INLINE void
__wt_cache_image_incr(WT_SESSION_IMPL *session, uint8_t image_type, uint32_t image_size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;
    bool is_disagg;

    btree = S2BT(session);
    cache = S2C(session)->cache;
    is_disagg = __wt_conn_is_disagg(session);

    if (WT_PAGE_TYPE_IS_INTERNAL(image_type)) {
        (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_image_intl, image_size);
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_image_intl_ingest, image_size);
            else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_image_intl_stable, image_size);
        }
    } else {
        (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_image_leaf, image_size);
        if (is_disagg) {
            if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT))
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_image_leaf_ingest, image_size);
            else if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
                (void)__wt_atomic_add_uint64_relaxed(&cache->bytes_image_leaf_stable, image_size);
        }
    }
}

/*
 * __wt_cache_page_image_decr --
 *     Decrement a page image's size in the cache.
 */
static WT_INLINE void
__wt_cache_page_image_decr(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    __wt_cache_image_decr(session, page->type, page->dsk->mem_size);
}

/*
 * __wt_cache_page_image_incr --
 *     Increment a page image's size in the cache.
 */
static WT_INLINE void
__wt_cache_page_image_incr(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    __wt_cache_image_incr(session, page->type, page->dsk->mem_size);
}

/*
 * __wt_update_list_memsize --
 *     The size in memory of a list of updates.
 */
static WT_INLINE size_t
__wt_update_list_memsize(WT_UPDATE *upd)
{
    size_t upd_size;

    for (upd_size = 0; upd != NULL; upd = upd->next)
        upd_size += WT_UPDATE_MEMSIZE(upd);

    return (upd_size);
}

/*
 * __wt_page_modify_init --
 *     A page is about to be modified, allocate the modification structure.
 */
static WT_INLINE int
__wt_page_modify_init(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    return (page->modify == NULL ? __wt_page_modify_alloc(session, page) : 0);
}

/*
 * __wt_btree_uses_hs_pass_gen --
 *     Only fuzzy checkpoints use the pass generation, and only for the local history store.
 */
static WT_INLINE bool
__wt_btree_uses_hs_pass_gen(WT_SESSION_IMPL *session)
{
    return (WT_IS_HS(session->dhandle) && !WT_IS_SHARED_HS(S2BT(session)) &&
      !F_ISSET(S2C(session), WT_CONN_PRECISE_CHECKPOINT));
}

/*
 * __wt_page_modify_mark_first_dirty --
 *     Mark the page's first dirty information with a value that checkpoint never skips.
 */
static WT_INLINE void
__wt_page_modify_mark_first_dirty(WT_SESSION_IMPL *session, WT_PAGE_MODIFY *mod)
{
    if (WT_IS_HS(session->dhandle))
        mod->first_dirty.hs_pass_gen = WT_HS_GEN_NONE;
    else
        mod->first_dirty.txn = WT_TXN_FIRST;
}

/*
 * __wt_page_only_modify_set --
 *     Mark the page (but only the page) dirty.
 */
static WT_INLINE void
__wt_page_only_modify_set(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_BTREE *btree;

    btree = S2BT(session);

    WT_ASSERT(session, !F_ISSET(session->dhandle, WT_DHANDLE_DEAD));

    WT_ASSERT_ALWAYS(session, !F_ISSET(page->modify, WT_PAGE_MODIFY_EXCLUSIVE),
      "Illegal attempt to modify a page that is being exclusively reconciled");

    if (F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY))
        return;

    /* A page being instantiated ends up clean, don't dirty it. */
    if (F_ISSET(page->modify, WT_PAGE_MODIFY_INSTANTIATING))
        return;

    WT_ASSERT(session, WT_BTREE_DISAGG_DIRTY_ALLOWED(session));

    /*
     * This is a relatively complex dance of operations so pay attention prior to modifying the code
     * further. Firstly, the atomic increment on page state to mark the page as dirty is effectively
     * a release operation. All modifications to the page must be visible prior to the page state
     * being updated and/or marking the tree dirty. Otherwise checkpoints and/or page reconciliation
     * may be looking at a clean page/tree.
     *
     * Whenever we transition a page from clean to dirty we update the cache and transactional
     * information. However we cannot do this in a locked way as too many threads could be
     * concurrently trying to read, or update the page state.
     *
     * If there is a low number of dirty _leaf_ pages in the cache we need to increase the dirty
     * cache size prior to finding out if our current thread was the thread that successfully
     * dirtied the page for the first time. Essentially we have two operations that we cannot
     * perform atomically:
     *  1: Setting the page modify state to be dirty.
     *  2: Increasing the dirty bytes in the cache.
     *
     * In theory if checkpoint or reconciliation happened on the page between us dirtying it and the
     * bytes in cache being incremented we could unintentionally end up negative bytes in the cache.
     * Importantly this behavior can only happen with the pages belonging to the metadata file or
     * the history store as they operate at lower isolation levels to committed.
     */

    /*
     * Firstly do an acquire load on page->state, when we do a write to page->state we expect that
     * to be release operation ordering the write of the page content prior to the write of state.
     * Hence we pair that with an acquire load.
     */
    uint32_t page_state = __wt_atomic_load_uint32_acquire(&page->modify->page_state);
    uint64_t last_running = WT_TXN_NONE;
    uint64_t hs_pass_gen = WT_HS_GEN_NONE;
    if (page_state == WT_PAGE_CLEAN) {
        /*
         * Read the value recorded as the time the page became dirty before the atomic increment of
         * the page state below, which is what marks the page dirty. Only the thread that wins that
         * increment records the value; threads that add content later see the page already dirty
         * and record nothing. So the value must not be newer than the moment the page became dirty.
         * Read after the increment, the oldest running ID could have moved past a transaction that
         * modified the page in between, and a checkpoint whose snapshot includes that transaction
         * would skip the page. Likewise the history store pass generation could belong to a pass
         * started in between, and that pass would skip the page, dropping content other threads
         * added before it started. A relaxed read is enough, the sequentially consistent increment
         * keeps it before the page becomes dirty. Only fuzzy checkpoints use the generation.
         */
        if (__wt_btree_uses_hs_pass_gen(session))
            hs_pass_gen = __wt_atomic_load_uint64_relaxed(&S2C(session)->hs_pass_gen);
        else
            last_running =
              __wt_atomic_load_uint64_v_relaxed(&S2C(session)->txn_global.last_running);
    }

    bool increase_dirty_size_first = false;
    size_t page_memory_footprint = __wt_atomic_load_size_relaxed(&page->memory_footprint);
    uint64_t dirty_leaf_pages_total =
      __wt_atomic_load_uint64_relaxed(&S2C(session)->cache->pages_dirty_leaf);
    if (!WT_PAGE_IS_INTERNAL(page) && page_state == WT_PAGE_CLEAN && dirty_leaf_pages_total < 10 &&
      (WT_IS_ANY_METADATA(session->dhandle) || WT_IS_HS(session->dhandle))) {
        increase_dirty_size_first = true;
        __wt_cache_dirty_incr_size(session, page_memory_footprint, false);
    }
    /*
     * This is the atomic operation referenced in the comment above. We use it as a weak compare and
     * swap. The atomic operation returns the value post addition, thus if we are the first to
     * increment it we will enter the if statement, no other thread can. If the other thread also
     * increased the dirty size first, it will need to undo its work.
     */
    if (__wt_atomic_add_uint32(&page->modify->page_state, 1) == WT_PAGE_DIRTY_FIRST) {
        if (!increase_dirty_size_first)
            __wt_cache_dirty_incr_size(session, page_memory_footprint, WT_PAGE_IS_INTERNAL(page));
        /*
         * These statistics are never decreased, so there is no need to increment them before
         * performing the compare-and-swap operation.
         */
        (void)__wt_atomic_add_uint64_relaxed(
          &S2C(session)->cache->bytes_dirty_total, page_memory_footprint);
        (void)__wt_atomic_add_uint64_relaxed(&btree->bytes_dirty_total, page_memory_footprint);
        /*
         * The bytes dirty count for a page is decreased later when the page is marked clean, so
         * there's no need to decrease it within this function. As a result, it also doesn't need to
         * be incremented before the compare-and-swap operation.
         */
        (void)__wt_atomic_add_uint64_relaxed(&page->modify->bytes_dirty, page_memory_footprint);

        __wt_evict_page_first_dirty(session, page);

        /*
         * We won the race to dirty the page, but another thread could have committed in the
         * meantime, and the last_running field been updated past it. That is all very unlikely, but
         * not impossible, so we take care to read the global state before the atomic increment.
         *
         * If the page was dirty on entry, then last_running == WT_TXN_NONE. The page could have
         * become clean since then, if reconciliation completed. In that case, we leave the previous
         * value for first_dirty.txn rather than potentially racing to update it, at worst, we'll
         * unnecessarily write a page in a checkpoint.
         */
        if (hs_pass_gen != WT_HS_GEN_NONE)
            __wt_atomic_store_uint64_relaxed(&page->modify->first_dirty.hs_pass_gen, hs_pass_gen);
        else if (last_running != WT_TXN_NONE)
            __wt_tsan_suppress_store_uint64(&page->modify->first_dirty.txn, last_running);
    } else if (increase_dirty_size_first)
        __wt_cache_dirty_decr_size(session, page_memory_footprint, false);

    /*
     * Check if this is the largest transaction ID to update the page. The update_txn is used as a
     * heuristic and therefore can be a little fuzzy, otherwise this would need to be a compare and
     * swap.
     */
    if (__wt_atomic_load_uint64_relaxed(&page->modify->update_txn) < session->txn->time_point.id)
        __wt_atomic_store_uint64_relaxed(&page->modify->update_txn, session->txn->time_point.id);
}

/*
 * __wt_tree_modify_set --
 *     Mark the tree dirty.
 */
static WT_INLINE void
__wt_tree_modify_set(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;

    btree = S2BT(session);
    conn = S2C(session);

    if (F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY))
        return;

    WT_ASSERT(session, WT_BTREE_DISAGG_DIRTY_ALLOWED(session));

    /*
     * Test before setting the dirty flag, it's a hot cache line.
     *
     * The tree's modified flag is cleared by the checkpoint thread: set it and insert a barrier
     * before dirtying the page. (I don't think it's a problem if the tree is marked dirty with all
     * the pages clean, it might result in an extra checkpoint that doesn't do any work but it
     * shouldn't cause problems; regardless, let's play it safe.)
     */
    if (!__wt_atomic_load_bool_relaxed(&btree->modified)) {
        /* Assert we never dirty a checkpoint handle. */
        WT_ASSERT(session, !WT_READING_CHECKPOINT(session));

        /*
         * We should never set a btree dirty when checkpoint is triggered by RTS, recovery or when
         * closing the connection. Those specific scenarios should always leave the database clean.
         * The only exception is the metadata trees: they are expected to be marked as dirty
         * whenever a btree is checkpointed.
         */
        if (WT_SESSION_BTREE_SYNC(session) && !WT_IS_ANY_METADATA(session->dhandle) &&
          !FLD_ISSET(conn->timing_stress_flags, WT_TIMING_STRESS_CHECKPOINT_EVICT_PAGE)) {
            WT_ASSERT_ALWAYS(session, !F_ISSET(session, WT_SESSION_ROLLBACK_TO_STABLE), "%s",
              "A btree is marked dirty during RTS");
            WT_ASSERT_ALWAYS(session,
              !F_ISSET(conn, WT_CONN_RECOVERING) &&
                !F_ISSET_ATOMIC_32(conn, WT_CONN_CLOSING_CHECKPOINT),
              "%s", "A btree is marked dirty during recovery or shutdown");
        }
        __wt_atomic_store_bool_relaxed(&btree->modified, true);
        WT_FULL_BARRIER();

        /*
         * There is a potential race where checkpoint walks the tree and marks it as clean before a
         * page is subsequently marked as dirty, leaving us with a dirty page on a clean tree. Yield
         * here to encourage this scenario and ensure we're handling it correctly.
         */
        WT_DIAGNOSTIC_YIELD;
    }

    /*
     * The btree may already be marked dirty while the connection is still clean; mark the
     * connection dirty outside the test of the btree state.
     */
    if (!conn->modified)
        conn->modified = true;
}

/*
 * __wt_page_write_gen --
 *     Return the write generation of the page's backing block.
 */
static WT_INLINE uint64_t
__wt_page_write_gen(WT_PAGE *page)
{
    /*
     * A page that stays in memory after reconciliation writes a new backing block keeps its old
     * disk image, so the new block's write generation is recorded separately.
     */
    if (page->modify != NULL && page->modify->rec_write_gen != 0)
        return (page->modify->rec_write_gen);

    return (page->dsk == NULL ? 0 : page->dsk->write_gen);
}

/*
 * __wt_page_modify_clear --
 *     Clean a modified page.
 */
static WT_INLINE void
__wt_page_modify_clear(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    /*
     * The page must be held exclusive when this call is made, this call can only be used when the
     * page is owned by a single thread.
     *
     * Allow the call to be made on clean pages.
     */
    if (__wt_page_is_modified(page)) {
        WT_ASSERT_ALWAYS(session,
          F_ISSET(session->dhandle, WT_DHANDLE_DEAD) ||
            F_ISSET_ATOMIC_32(S2C(session), WT_CONN_CLOSING) || !__wt_page_is_reconciling(page),
          "Illegal attempt to mark a page clean that is being reconciled");

        /*
         * The only part where ordering matters is during reconciliation where updates on other
         * threads are performing writes to the page state that need to be visible to the
         * reconciliation thread.
         *
         * Since clearing of the page state is not going to be happening during reconciliation on a
         * separate thread, there's no release barrier needed here.
         */
        __wt_atomic_store_uint32_relaxed(&page->modify->page_state, WT_PAGE_CLEAN);
        page->modify->flags = 0;
        __wt_cache_dirty_decr(session, page);
    }
}

/*
 * __wt_page_modify_set --
 *     Mark the page and tree dirty.
 */
static WT_INLINE void
__wt_page_modify_set(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_BTREE *btree;

    btree = S2BT(session);

    /*
     * Prepared records in the datastore require page updates, even for read-only handles, don't
     * mark the tree or page dirty.
     */
    if (F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY))
        return;

    /*
     * Instantiating updates onto a page that has just been read is internal bookkeeping: the page
     * is left clean, so dirtying the tree here would cost a checkpoint of a tree with no
     * user-visible change.
     */
    if (F_ISSET(page->modify, WT_PAGE_MODIFY_INSTANTIATING))
        return;

    WT_ASSERT(session, WT_BTREE_DISAGG_DIRTY_ALLOWED(session));

    /*
     * Mark the tree dirty (even if the page is already marked dirty), newly created pages to
     * support "empty" files are dirty, but the file isn't marked dirty until there's a real change
     * needing to be written.
     */
    __wt_tree_modify_set(session);

    __wt_page_only_modify_set(session, page);

    /*
     * We need to make sure a checkpoint doesn't come through and mark the tree clean before we have
     * a chance to mark the page dirty. Otherwise, the checkpoint may also visit the page before it
     * is marked dirty and skip it without also marking the tree clean. Worst case scenario with
     * this approach is that a future checkpoint reviews the tree again unnecessarily - however, it
     * is likely this is necessary since the update triggering this modify set would not be included
     * in the checkpoint. If hypothetically a checkpoint came through after the page was modified
     * and before the tree is marked dirty again, that is fine. The transaction installing this
     * update wasn't visible to the checkpoint, so it's reasonable for the tree to remain dirty.
     */
    __wt_tree_modify_set(session);
}

/*
 * __wt_page_parent_modify_set --
 *     Mark the parent page, and optionally the tree, dirty.
 */
static WT_INLINE int
__wt_page_parent_modify_set(WT_SESSION_IMPL *session, WT_REF *ref, bool page_only)
{
    WT_BTREE *btree;
    WT_PAGE *parent;

    btree = S2BT(session);

    if (F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY))
        return (0);

    WT_ASSERT(session, WT_BTREE_DISAGG_DIRTY_ALLOWED(session));

    /*
     * This function exists as a place to stash this comment. There are a few places where we need
     * to dirty a page's parent. The trick is the page's parent might split at any point, and the
     * page parent might be the wrong parent at any particular time. We ignore this and dirty
     * whatever page the page's reference structure points to. This is safe because if we're
     * pointing to the wrong parent, that parent must have split, deepening the tree, which implies
     * marking the original parent and all of the newly-created children as dirty. In other words,
     * if we have the wrong parent page, everything was marked dirty already.
     */
    parent = (WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home);
    WT_RET(__wt_page_modify_init(session, parent));
    if (page_only)
        __wt_page_only_modify_set(session, parent);
    else
        __wt_page_modify_set(session, parent);
    return (0);
}

/*
 * __wt_off_page --
 *     Return if a pointer references off-page data.
 */
static WT_INLINE bool
__wt_off_page(WT_PAGE *page, const void *p)
{
    /*
     * There may be no underlying page, in which case the reference is off-page by definition.
     */
    return (page->dsk == NULL || p < (void *)page->dsk ||
      p >= (void *)((uint8_t *)page->dsk + page->dsk->mem_size));
}

/*
 * __wt_ref_key --
 *     Return a reference to a row-store internal page key as cheaply as possible.
 */
static WT_INLINE void
__wt_ref_key(WT_PAGE *page, WT_REF *ref, void *keyp, size_t *sizep)
{
    uintptr_t v;
    void *ikey;

/*
 * An internal page key is in one of two places: if we instantiated the
 * key (for example, when reading the page), WT_REF.ref_ikey references
 * a WT_IKEY structure, otherwise WT_REF.ref_ikey references an on-page
 * key offset/length pair.
 *
 * Now the magic: allocated memory must be aligned to store any standard
 * type, and we expect some standard type to require at least quad-byte
 * alignment, so allocated memory should have some clear low-order bits.
 * On-page objects consist of an offset/length pair: the maximum page
 * size currently fits into 29 bits, so we use the low-order bits of the
 * pointer to mark the other bits of the pointer as encoding the key's
 * location and length.  This breaks if allocated memory isn't aligned,
 * of course.
 *
 * In this specific case, we use bit 0x01 to mark an on-page key, else
 * it's a WT_IKEY reference.  The bit pattern for internal row-store
 * on-page keys is:
 *	32 bits		key length
 *	31 bits		page offset of the key's bytes,
 *	 1 bits		flags
 */
#define WT_IK_FLAG 0x01
#define WT_IK_ENCODE_KEY_LEN(v) ((uintptr_t)(v) << 32)
#define WT_IK_DECODE_KEY_LEN(v) ((v) >> 32)
#define WT_IK_ENCODE_KEY_OFFSET(v) ((uintptr_t)(v) << 1)
#define WT_IK_DECODE_KEY_OFFSET(v) (((v) & 0xFFFFFFFF) >> 1)
    /*
     * Read the key once: both forms are valid at any instant, but the flag test and the value used
     * have to agree. A split can instantiate the key underneath us, so a caller handed an
     * instantiated key has to see its contents. That is consume ordering, which we spell as acquire
     * because consume is not usable in practice; pairs with the release store that publishes an
     * instantiated key.
     *
     * This says nothing about which page the key belongs to. An encoded key is an offset into the
     * disk image of the page it was encoded from, so the caller owes us a page it is valid against.
     */
    ikey = __wt_atomic_load_ptr_acquire(&ref->ref_ikey);
    v = (uintptr_t)ikey;
    if (v & WT_IK_FLAG) {
        *(void **)keyp = WT_PAGE_REF_OFFSET(page, WT_IK_DECODE_KEY_OFFSET(v));
        *sizep = WT_IK_DECODE_KEY_LEN(v);
    } else {
        *(void **)keyp = WT_IKEY_DATA(ikey);
        *sizep = ((WT_IKEY *)ikey)->size;
    }
}

/*
 * __wt_ref_key_home --
 *     Return a reference to a row-store internal page key, relative to the reference's own home
 *     page.
 */
static WT_INLINE void
__wt_ref_key_home(WT_REF *ref, void *keyp, size_t *sizep)
{
    WT_PAGE *home;

    /*
     * A split instantiates a moved reference's key before pointing the reference at a newly created
     * page, which has no disk image. Acquire the home page so the key cannot be read from an
     * earlier state than it: a new home page paired with a still-encoded key decodes the offset
     * against a NULL image and yields the offset itself as the key. The acquire belongs on this
     * read, not on the key, because it has to keep the read that follows from moving ahead of it.
     * Pairs with the release store that publishes a new home page.
     *
     * Callers holding the page a reference was encoded against decode against it directly; a stale
     * encoded key is still correct there, so they need no ordering.
     */
    home = (WT_PAGE *)__wt_atomic_load_ptr_acquire(&ref->home);
    __wt_ref_key(home, ref, keyp, sizep);
}

/*
 * __wt_ref_key_onpage_set --
 *     Set a WT_REF to reference an on-page key.
 */
static WT_INLINE void
__wt_ref_key_onpage_set(WT_PAGE *page, WT_REF *ref, WT_CELL_UNPACK_ADDR *unpack)
{
    uintptr_t v;

    /*
     * See the comment in __wt_ref_key for an explanation of the magic.
     */
    v = WT_IK_ENCODE_KEY_LEN(unpack->size) |
      WT_IK_ENCODE_KEY_OFFSET(WT_PAGE_DISK_OFFSET(page, unpack->data)) | WT_IK_FLAG;
    ref->ref_ikey = (void *)v;
}

/*
 * __wt_ref_key_instantiated --
 *     Return if a WT_REF key is instantiated.
 */
static WT_INLINE WT_IKEY *
__wt_ref_key_instantiated(WT_REF *ref)
{
    void *ikey;

    /*
     * See the comment in __wt_ref_key for an explanation of the magic. Read once so the flag test
     * and the returned value can't disagree, and acquire so a caller that sees the key can safely
     * dereference it: consume ordering is what that needs, but acquire is how we spell it. Pairs
     * with the release store that publishes an instantiated key.
     */
    ikey = __wt_atomic_load_ptr_acquire(&ref->ref_ikey);
    return ((uintptr_t)ikey & WT_IK_FLAG ? NULL : (WT_IKEY *)ikey);
}

/*
 * __wt_ref_key_clear --
 *     Clear a WT_REF key.
 */
static WT_INLINE void
__wt_ref_key_clear(WT_REF *ref)
{
    /*
     * The key union has 2 8B fields; this is equivalent to:
     *
     *	ref->ref_recno = WT_RECNO_OOB;
     *	ref->ref_ikey = NULL;
     */
    ref->ref_recno = 0;
}

/*
 * __wt_row_leaf_key_info --
 *     Return a row-store leaf page key referenced by a WT_ROW if it can be had without unpacking a
 *     cell, and information about the cell, if the key isn't cheaply available.
 */
static WT_INLINE void
__wt_row_leaf_key_info(WT_PAGE *page, void *copy, WT_IKEY **ikeyp, WT_CELL **cellp, void *datap,
  size_t *sizep, uint8_t *prefixp)
{
    WT_IKEY *ikey;
    uintptr_t v;

    v = (uintptr_t)copy;

    /*
     * A row-store leaf page key is in one of two places: if instantiated, the WT_ROW pointer
     * references a WT_IKEY structure, otherwise, it references an on-page item. Further, on-page
     * items are in one of two states: if the key is a simple key (not an overflow key, which is
     * likely), the key's offset, size and prefix is encoded in the 8B of pointer. Otherwise, the
     * offset is to the key's on-page cell.
     *
     * This function returns information from a set of things about the key (WT_IKEY reference, cell
     * reference and/or key/length/prefix triplet). Our callers know the order we resolve items and
     * what information will be returned. Specifically, the caller gets a key (in the form of a
     * pointer to the bytes, a length and a prefix length in all cases where we can get it without
     * unpacking a cell), plus an optional WT_IKEY reference, and in all cases, a pointer to the
     * on-page cell. Our caller's test is generally if there is a returned key or not, falling back
     * to the returned cell.
     *
     * Now the magic: allocated memory must be aligned to store any standard type and we expect some
     * standard type to require at least quad-byte alignment, so allocated memory should have two
     * clear low-order bits. On-page objects consist of an offset/length pair and a prefix in the
     * case of a key: the maximum page size is 29 bits (512MB), the remaining bits hold the key or
     * value location and bytes. This breaks if allocated memory isn't aligned, of course.
     *
     * In this specific case, we use bit 0x01 to mark an on-page cell, bit 0x02 to mark an on-page
     * key, 0x03 to mark an on-page key/value pair, otherwise it's a WT_IKEY reference. The bit
     * pattern for on-page cells is:
     *
     *  29 bits		offset of the key's cell (512MB)
     *   2 bits		0x01 flag
     *
     * The on-page cell is our fallback: if a key or value won't fit into our encoding (unlikely,
     * but possible), we fall back to using a cell reference, which obviously has enough room for
     * all possible values.
     *
     * The next encoding is for on-page keys:
     *
     *  19 bits		key's length (512KB)
     *   6 bits		offset of the key's bytes from the key's cell (32B)
     *   8 bits		key's prefix length (256B, the maximum possible value)
     *  29 bits		offset of the key's cell (512MB)
     *   2 bits		0x02 flag
     *
     * But, while that allows us to skip decoding simple key cells, we also want to skip decoding
     * value cells in the case where the value cell is also simple/short. We use bit 0x03 to mark
     * an encoded on-page key and value pair. The encoding for on-page key/value pairs is:
     *
     *  13 bits		value's length (8KB)
     *   6 bits		offset of the value's bytes from the end of the key's cell (32B)
     *  12 bits		key's length (4KB)
     *   6 bits		offset of the key's bytes from the key's cell (32B)
     *   8 bits		key's prefix length (256B, the maximum possible value)
     *  17 bits		offset of the key's cell (128KB)
     *   2 bits		0x03 flag
     *
     * A reason for the complexity here is we need to be able to find the key and value cells from
     * the encoded form: for that reason we store an offset to the key cell plus a second offset to
     * the start of the key's bytes. Finding the value cell is reasonably straight-forward, we use
     * the location of the key to find the cell immediately following the key.
     *
     * A simple extension of this encoding would be to encode zero-length values similarly to how we
     * encode short values. However, zero-length values are noted by adjacent key cells on the page,
     * and we detect that without decoding the second cell by checking the cell's type byte. Tests
     * indicate it's slightly slower to encode missing value cells than to check the cell type, so
     * we don't bother with the encoding.
     *
     * Generally, the bitfields are expected to be larger than the stored items (4/8KB keys/values,
     * 128KB pages), but the underlying limits are larger and we can see items we cannot encode in
     * this way.  For example, if an application creates pages larger than 128KB, encoded key/value
     * offsets after the maximum offset (the offsets of cells at the end of the page), couldn't be
     * encoded. If that's not working, these bit patterns can be changed as they are in-memory only
     * (we could even tune for specific workloads in specific trees).
     */
#define WT_KEY_FLAG_BITS 0x03

#define WT_CELL_FLAG 0x01
/* key cell offset field size can hold maximum value, WT_CELL_MAX_KEY_CELL_OFFSET not needed. */
#define WT_CELL_ENCODE_OFFSET(v) ((uintptr_t)(v) << 2)
#define WT_CELL_DECODE_OFFSET(v) ((v) >> 2)

#define WT_K_FLAG 0x02
#define WT_K_MAX_KEY_LEN (0x80000 - 1)
#define WT_K_DECODE_KEY_LEN(v) (((v) & 0xffffe00000000000) >> 45)
#define WT_K_ENCODE_KEY_LEN(v) ((uintptr_t)(v) << 45)
#define WT_K_MAX_KEY_OFFSET (0x40 - 1)
#define WT_K_DECODE_KEY_OFFSET(v) (((v) & 0x001f8000000000) >> 39)
#define WT_K_ENCODE_KEY_OFFSET(v) ((uintptr_t)(v) << 39)
/* Key prefix field size can hold maximum value, WT_K_MAX_KEY_PREFIX not needed. */
#define WT_K_DECODE_KEY_PREFIX(v) (((v) & 0x00007f80000000) >> 31)
#define WT_K_ENCODE_KEY_PREFIX(v) ((uintptr_t)(v) << 31)
/* Key cell offset field size can hold maximum value, WT_K_MAX_KEY_CELL_OFFSET not needed. */
#define WT_K_DECODE_KEY_CELL_OFFSET(v) (((v) & 0x0000007ffffffc) >> 2)
#define WT_K_ENCODE_KEY_CELL_OFFSET(v) ((uintptr_t)(v) << 2)

#define WT_KV_FLAG 0x03
#define WT_KV_MAX_VALUE_LEN (0x2000 - 1)
#define WT_KV_DECODE_VALUE_LEN(v) (((v) & 0xfff8000000000000) >> 51)
#define WT_KV_ENCODE_VALUE_LEN(v) ((uintptr_t)(v) << 51)
#define WT_KV_MAX_VALUE_OFFSET (0x40 - 1)
#define WT_KV_DECODE_VALUE_OFFSET(v) (((v) & 0x07e00000000000) >> 45)
#define WT_KV_ENCODE_VALUE_OFFSET(v) ((uintptr_t)(v) << 45)
#define WT_KV_MAX_KEY_LEN (0x1000 - 1)
#define WT_KV_DECODE_KEY_LEN(v) (((v) & 0x001ffe00000000) >> 33)
#define WT_KV_ENCODE_KEY_LEN(v) ((uintptr_t)(v) << 33)
/* Key offset encoding is the same for key and key/value forms, WT_KV_MAX_KEY_OFFSET not needed. */
#define WT_KV_DECODE_KEY_OFFSET(v) (((v) & 0x000001f8000000) >> 27)
#define WT_KV_ENCODE_KEY_OFFSET(v) ((uintptr_t)(v) << 27)
/* Key prefix encoding is the same for key and key/value forms, WT_KV_MAX_KEY_PREFIX not needed. */
#define WT_KV_DECODE_KEY_PREFIX(v) (((v) & 0x00000007f80000) >> 19)
#define WT_KV_ENCODE_KEY_PREFIX(v) ((uintptr_t)(v) << 19)
#define WT_KV_MAX_KEY_CELL_OFFSET (0x20000 - 1)
#define WT_KV_DECODE_KEY_CELL_OFFSET(v) (((v) & 0x0000000007fffc) >> 2)
#define WT_KV_ENCODE_KEY_CELL_OFFSET(v) ((uintptr_t)(v) << 2)

    switch (v & WT_KEY_FLAG_BITS) {
    case WT_CELL_FLAG: /* On-page cell. */
        if (ikeyp != NULL)
            *ikeyp = NULL;
        if (cellp != NULL)
            *cellp = (WT_CELL *)WT_PAGE_REF_OFFSET(page, WT_CELL_DECODE_OFFSET(v));
        if (datap != NULL) {
            *(void **)datap = NULL;
            *sizep = 0;
            *prefixp = 0;
        }
        break;
    case WT_K_FLAG: /* Encoded key. */
        if (ikeyp != NULL)
            *ikeyp = NULL;
        if (cellp != NULL)
            *cellp = (WT_CELL *)WT_PAGE_REF_OFFSET(page, WT_K_DECODE_KEY_CELL_OFFSET(v));
        if (datap != NULL) {
            *(void **)datap =
              WT_PAGE_REF_OFFSET(page, WT_K_DECODE_KEY_CELL_OFFSET(v) + WT_K_DECODE_KEY_OFFSET(v));
            *sizep = WT_K_DECODE_KEY_LEN(v);
            *prefixp = (uint8_t)WT_K_DECODE_KEY_PREFIX(v);
        }
        break;
    case WT_KV_FLAG: /* Encoded key/value pair. */
        if (ikeyp != NULL)
            *ikeyp = NULL;
        if (cellp != NULL)
            *cellp = (WT_CELL *)WT_PAGE_REF_OFFSET(page, WT_KV_DECODE_KEY_CELL_OFFSET(v));
        if (datap != NULL) {
            *(void **)datap = WT_PAGE_REF_OFFSET(
              page, WT_KV_DECODE_KEY_CELL_OFFSET(v) + WT_KV_DECODE_KEY_OFFSET(v));
            *sizep = WT_KV_DECODE_KEY_LEN(v);
            *prefixp = (uint8_t)WT_KV_DECODE_KEY_PREFIX(v);
        }
        break;
    default: /* Instantiated key. */
        ikey = (WT_IKEY *)copy;
        if (ikeyp != NULL)
            *ikeyp = ikey;
        if (cellp != NULL)
            *cellp = ikey->cell_offset == 0 ?
              NULL :
              (WT_CELL *)WT_PAGE_REF_OFFSET(page, ikey->cell_offset);
        if (datap != NULL) {
            *(void **)datap = WT_IKEY_DATA(ikey);
            *sizep = ikey->size;
            *prefixp = 0;
        }
        break;
    }
}

/*
 * __wt_row_leaf_key_set --
 *     Set a WT_ROW to reference an on-page row-store leaf key.
 */
static WT_INLINE void
__wt_row_leaf_key_set(WT_PAGE *page, WT_ROW *rip, WT_CELL_UNPACK_KV *unpack)
{
    uintptr_t key_offset, v;

    /*
     * See the comment in __wt_row_leaf_key_info for an explanation of the magic.
     *
     * Not checking the prefix and cell offset sizes, the fields hold any legitimate value.
     */
    key_offset = (uintptr_t)WT_PTRDIFF(unpack->data, unpack->cell);
    if (unpack->type != WT_CELL_KEY || key_offset > WT_K_MAX_KEY_OFFSET ||
      unpack->size > WT_K_MAX_KEY_LEN)
        v = WT_CELL_ENCODE_OFFSET(WT_PAGE_DISK_OFFSET(page, unpack->cell)) | WT_CELL_FLAG;
    else
        v = WT_K_ENCODE_KEY_CELL_OFFSET(WT_PAGE_DISK_OFFSET(page, unpack->cell)) |
          WT_K_ENCODE_KEY_PREFIX(unpack->prefix) | WT_K_ENCODE_KEY_OFFSET(key_offset) |
          WT_K_ENCODE_KEY_LEN(unpack->size) | WT_K_FLAG;

    WT_ROW_KEY_SET(rip, v);
}

/*
 * __wt_row_leaf_value_set --
 *     Set a WT_ROW to reference an on-page row-store leaf key and value pair, if possible.
 */
static WT_INLINE void
__wt_row_leaf_value_set(WT_ROW *rip, WT_CELL_UNPACK_KV *unpack)
{
    uintptr_t value_offset, value_size, v;

    /* The row-store key can change underfoot; explicitly take a copy. */
    v = (uintptr_t)WT_ROW_KEY_COPY(rip);

    /*
     * See the comment in __wt_row_leaf_key_info for an explanation of the magic.
     *
     * Only encoded keys can be upgraded to encoded key/value pairs.
     */
    if ((v & WT_KEY_FLAG_BITS) != WT_K_FLAG)
        return;

    if (WT_K_DECODE_KEY_CELL_OFFSET(v) > WT_KV_MAX_KEY_CELL_OFFSET) /* Key cell offset */
        return;
    /*
     * Not checking the prefix size, the field sizes are the same in both encodings.
     *
     * Not checking the key offset, the field sizes are the same in both encodings.
     */
    if (WT_K_DECODE_KEY_LEN(v) > WT_KV_MAX_KEY_LEN) /* Key len */
        return;

    value_offset = (uintptr_t)WT_PTRDIFF(unpack->data, unpack->cell);
    if (value_offset > WT_KV_MAX_VALUE_OFFSET) /* Value offset */
        return;
    value_size = unpack->size;
    if (value_size > WT_KV_MAX_VALUE_LEN) /* Value length */
        return;

    v = WT_KV_ENCODE_KEY_CELL_OFFSET(WT_K_DECODE_KEY_CELL_OFFSET(v)) |
      WT_KV_ENCODE_KEY_PREFIX(WT_K_DECODE_KEY_PREFIX(v)) |
      WT_KV_ENCODE_KEY_OFFSET(WT_K_DECODE_KEY_OFFSET(v)) |
      WT_KV_ENCODE_KEY_LEN(WT_K_DECODE_KEY_LEN(v)) | WT_KV_ENCODE_VALUE_OFFSET(value_offset) |
      WT_KV_ENCODE_VALUE_LEN(value_size) | WT_KV_FLAG;
    WT_ROW_KEY_SET(rip, v);
}

/*
 * __wt_row_leaf_key_free --
 *     Discard any memory allocated for an instantiated key.
 */
static WT_INLINE void
__wt_row_leaf_key_free(WT_SESSION_IMPL *session, WT_PAGE *page, WT_ROW *rip)
{
    WT_IKEY *ikey;
    void *copy;

    /* The row-store key can change underfoot; explicitly take a copy. */
    copy = WT_ROW_KEY_COPY(rip);

    /*
     * If the key was a WT_IKEY allocation (that is, if it points somewhere other than the original
     * page), free the memory.
     */
    __wt_row_leaf_key_info(page, copy, &ikey, NULL, NULL, NULL, NULL);
    __wt_free(session, ikey);
}

/*
 * __wt_row_leaf_key --
 *     Set a buffer to reference a row-store leaf page key as cheaply as possible.
 */
static WT_INLINE int
__wt_row_leaf_key(
  WT_SESSION_IMPL *session, WT_PAGE *page, WT_ROW *rip, WT_ITEM *key, bool instantiate)
{
    WT_CELL *cell;
    size_t group_size, key_size;
    uint32_t slot;
    uint8_t group_prefix, key_prefix;
    void *copy;
    const void *group_key, *key_data;

    /*
     * A front-end for __wt_row_leaf_key_work, here to inline fast paths.
     *
     * The row-store key can change underfoot; explicitly take a copy.
     */
    copy = WT_ROW_KEY_COPY(rip);

    /*
     * Handle keys taken directly from the disk image (which should be a common case), instantiated
     * keys (rare initially, but possibly more common as leaf page search instantiates keys), and
     * keys built using the most-used page key prefix.
     *
     * The most-used page key prefix: the longest group of compressed key prefixes on the page that
     * can be built from a single, fully instantiated key on the page, was tracked when the page was
     * read. Build keys in that group by appending the key's bytes to the root key from which it was
     * compressed.
     */
    __wt_row_leaf_key_info(page, copy, NULL, &cell, &key_data, &key_size, &key_prefix);
    if (key_data != NULL && key_prefix == 0) {
        key->data = key_data;
        key->size = key_size;
        return (0);
    }
    slot = WT_ROW_SLOT(page, rip);
    if (key_data != NULL && slot > page->prefix_start && slot <= page->prefix_stop) {
        /* The row-store key can change underfoot; explicitly take a copy. */
        copy = WT_ROW_KEY_COPY(&page->pg_row[page->prefix_start]);
        __wt_row_leaf_key_info(page, copy, NULL, NULL, &group_key, &group_size, &group_prefix);
        if (group_key != NULL) {
            WT_RET(__wt_buf_init(session, key, key_prefix + key_size));
            memcpy(key->mem, group_key, key_prefix);
            memcpy((uint8_t *)key->mem + key_prefix, key_data, key_size);
            key->size = key_prefix + key_size;
            return (0);
        }
    }

    /*
     * The alternative is an on-page cell with some kind of compressed or overflow key that's never
     * been instantiated. Call the underlying worker function to figure it out.
     */
    return (__wt_row_leaf_key_work(session, page, rip, key, instantiate));
}

/*
 * __wt_row_leaf_key_instantiate --
 *     Instantiate the keys on a leaf page as needed.
 */
static WT_INLINE int
__wt_row_leaf_key_instantiate(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_CELL *cell;
    WT_DECL_ITEM(key);
    WT_DECL_RET;
    WT_ROW *rip;
    size_t key_size;
    uint32_t i, slot;
    uint8_t key_prefix;
    u_int skip;
    void *copy;
    const void *key_data;

    /*
     * Cursor previous traversals will be too slow in the case of a set of prefix-compressed keys
     * requiring long roll-forward processing. In the worst case, each key would require processing
     * every key appearing before it on the page as we walk backwards through the page. If we're
     * doing a cursor previous call, and this page has never been checked for excessively long
     * stretches of prefix-compressed keys, do it now.
     */
    if (F_ISSET_ATOMIC_16(page, WT_PAGE_BUILD_KEYS))
        return (0);
    F_SET_ATOMIC_16(page, WT_PAGE_BUILD_KEYS);

    /* Walk the keys, making sure there's something easy to work with periodically. */
    skip = 0;
    WT_ROW_FOREACH (page, rip, i) {
        /*
         * Get the key's information. The row-store key can change underfoot; explicitly take a
         * copy.
         */
        copy = WT_ROW_KEY_COPY(rip);
        __wt_row_leaf_key_info(page, copy, NULL, &cell, &key_data, &key_size, &key_prefix);

        /*
         * If the key isn't prefix compressed, or is a prefix-compressed key we can derive from the
         * group record, we're done.
         */
        slot = WT_ROW_SLOT(page, rip);
        if (key_data != NULL &&
          (key_prefix == 0 || (slot > page->prefix_start && slot <= page->prefix_stop))) {
            skip = 0;
            continue;
        }

        /*
         * Skip overflow keys: we'll instantiate them on demand and they don't require any special
         * processing (but they don't help with long strings of prefix compressed keys, either, so
         * we'll likely want to instantiate the first key we find after a long stretch of overflow
         * keys). More importantly, we don't want to instantiate them for a cursor traversal, we
         * only want to instantiate them for a tree search, as that's likely to happen repeatedly.
         */
        if (__wt_cell_type(cell) == WT_CELL_KEY_OVFL) {
            ++skip;
            continue;
        }

        /*
         * If we skip 10 keys, instantiate one, limiting how far we're forced to roll backward. (The
         * value 10 was chosen for no particular reason.) There are still cases where we might not
         * need to instantiate this key (for example, a key too large to be encoded, but still
         * on-page and not prefix-compressed). Let the underlying worker function figure that out,
         * we should have found the vast majority of cases by now.
         */
        if (++skip >= 10) {
            if (key == NULL)
                WT_ERR(__wt_scr_alloc(session, 0, &key));
            WT_ERR(__wt_row_leaf_key(session, page, rip, key, true));
            skip = 0;
        }
    }

err:
    __wt_scr_free(session, &key);
    return (ret);
}

/*
 * __wt_row_leaf_value_is_encoded --
 *     Return if the value for a row-store leaf page is an encoded key/value pair.
 */
static WT_INLINE bool
__wt_row_leaf_value_is_encoded(WT_ROW *rip)
{
    uintptr_t v;

    /* The row-store key can change underfoot; explicitly take a copy. */
    v = (uintptr_t)WT_ROW_KEY_COPY(rip);

    /*
     * See the comment in __wt_row_leaf_key_info for an explanation of the magic.
     */
    return ((v & WT_KEY_FLAG_BITS) == WT_KV_FLAG);
}

/*
 * __wt_row_leaf_value --
 *     Return the value for a row-store leaf page encoded key/value pair.
 */
static WT_INLINE bool
__wt_row_leaf_value(WT_PAGE *page, WT_ROW *rip, WT_ITEM *value)
{
    uintptr_t v;

    /* The row-store key can change underfoot; explicitly take a copy. */
    v = (uintptr_t)WT_ROW_KEY_COPY(rip);

    if ((v & WT_KEY_FLAG_BITS) == WT_KV_FLAG) {
        /*
         * See the comment in __wt_row_leaf_key_info for an explanation of the magic.
         *
         * Normally a value is represented by the value's cell in the disk image (or an update), but
         * there is a fast path for returning a simple value, where it's worth the additional effort
         * of encoding the value in the per-row reference and retrieving it. This function does that
         * work, while most value retrieval goes through the "return the unpacked cell" version.
         *
         * The value's data is the page offset of the key's cell, plus the key's offset, plus the
         * key's size, plus the value's offset: in other words, we know where the key's cell starts,
         * the key's data ends the key's cell, and the value cell immediately follows, Skip past the
         * key cell to the value cell, then skip to the start of the value's data.
         */
        value->data = (uint8_t *)WT_PAGE_REF_OFFSET(page, WT_KV_DECODE_KEY_CELL_OFFSET(v)) +
          WT_KV_DECODE_KEY_OFFSET(v) + WT_KV_DECODE_KEY_LEN(v) + WT_KV_DECODE_VALUE_OFFSET(v);
        value->size = WT_KV_DECODE_VALUE_LEN(v);
        return (true);
    }
    return (false);
}

/*
 * __wt_row_leaf_value_cell --
 *     Return the unpacked value for a row-store leaf page key.
 */
static WT_INLINE void
__wt_row_leaf_value_cell(
  WT_SESSION_IMPL *session, WT_PAGE *page, WT_ROW *rip, WT_CELL_UNPACK_KV *vpack)
{
    WT_CELL *kcell, *vcell;
    WT_CELL_UNPACK_KV unpack;
    WT_IKEY *ikey;
    uintptr_t v;

    /* The row-store key can change underfoot; explicitly take a copy. */
    v = (uintptr_t)WT_ROW_KEY_COPY(rip);

    kcell = vcell = NULL;
    switch (v & WT_KEY_FLAG_BITS) {
    case WT_CELL_FLAG:
        /* We have a direct reference the key's cell, step past it to the value's cell. */
        kcell = (WT_CELL *)WT_PAGE_REF_OFFSET(page, WT_CELL_DECODE_OFFSET(v));
        break;
    case WT_K_FLAG:
        /* We have an encoded on-page key, the value's cell follows the key's data. */
        vcell = (WT_CELL *)((uint8_t *)WT_PAGE_REF_OFFSET(page, WT_K_DECODE_KEY_CELL_OFFSET(v)) +
          WT_K_DECODE_KEY_OFFSET(v) + WT_K_DECODE_KEY_LEN(v));
        break;
    case WT_KV_FLAG:
        /* We have an encoded on-page key/value pair, the value's cell follows the key's data. */
        vcell = (WT_CELL *)((uint8_t *)WT_PAGE_REF_OFFSET(page, WT_KV_DECODE_KEY_CELL_OFFSET(v)) +
          WT_KV_DECODE_KEY_OFFSET(v) + WT_KV_DECODE_KEY_LEN(v));
        break;
    default:
        /* We have an instantiated key, the key cell's offset is included in the structure. */
        ikey = (WT_IKEY *)v;
        kcell =
          ikey->cell_offset == 0 ? NULL : (WT_CELL *)WT_PAGE_REF_OFFSET(page, ikey->cell_offset);
        break;
    }

    /* If we only have the key cell, unpack it and skip past it to the value cell. */
    if (vcell == NULL) {
        __wt_cell_unpack_kv(session, page->dsk, kcell, &unpack);
        vcell = (WT_CELL *)((uint8_t *)unpack.cell + __wt_cell_total_len(&unpack));
    }

    __wt_cell_unpack_kv(session, page->dsk, __wt_cell_leaf_value_parse(page, vcell), vpack);
}

/*
 * __wt_ref_addr_copy --
 *     Return a copy of the WT_REF address information.
 */
static WT_INLINE bool
__wt_ref_addr_copy(WT_SESSION_IMPL *session, WT_REF *ref, WT_ADDR_COPY *copy)
{
    WT_ADDR *addr;
    WT_CELL_UNPACK_ADDR *unpack, _unpack;
    WT_PAGE *page;

    unpack = &_unpack;
    copy->del_set = false;

    WT_ASSERT_ALWAYS(session, __wt_session_gen(session, WT_GEN_SPLIT) != 0,
      "Any thread accessing ref address must hold a valid split generation");

    /*
     * To look at an on-page cell, we need to look at the parent page's disk image, and that can be
     * dangerous. The problem is if the parent page splits, deepening the tree. As part of that
     * process, the WT_REF WT_ADDRs pointing into the parent's disk image are copied into off-page
     * WT_ADDRs and swapped into place before ref->home is updated to the new child page. Read
     * ref->home first, with an acquire read, pairing with the release store of the new home after
     * the address has been swapped. This ensures that if we observe a new child page as home, the
     * read of ref->addr that follows also observes the corresponding off-page addr. The acquire on
     * the address read alone would not order it after the home read. The dangerous combination is
     * reading a new home with an old addr, as the on-page cell would be misinterpreted as an
     * off-page address.
     */
    page = (WT_PAGE *)__wt_atomic_load_ptr_acquire(&ref->home);

    addr = (WT_ADDR *)__wt_atomic_load_ptr_acquire(&ref->addr);
    /* If NULL, there is no information. */
    if (addr == NULL)
        return (false);

    /* If off-page, the pointer references a WT_ADDR structure. */
    if (__wt_off_page(page, addr)) {
        /*
         * A zero-length address copies nothing, so the caller would proceed on whatever its buffer
         * already held. Abort while the reference and the parent's image are still intact; the
         * block manager only catches this several frames later, with nothing naming the reference.
         */
        WT_ASSERT_ALWAYS(session, addr->block_cookie_size != 0,
          "%s: off-page ref address has zero length: ref %p, state %d",
          session->dhandle == NULL ? "[no dhandle]" : session->dhandle->name, (void *)ref,
          (int)WT_REF_GET_STATE(ref));
        WT_TIME_AGGREGATE_COPY(&copy->ta, &addr->ta);
        copy->type = addr->type;
        memcpy(copy->addr, addr->block_cookie, copy->size = addr->block_cookie_size);
        return (true);
    }

    /* If on-page, the pointer references a cell. */
    __wt_cell_unpack_addr(session, page->dsk, (WT_CELL *)addr, unpack);

    /*
     * As above. The address copy holds the length in a single byte, so an oversized length is
     * silently truncated rather than rejected. Zero-length address cells exist only as
     * WT_CELL_ADDR_DEL_VISIBLE_ALL, which the delta merge drops before the image is materialized.
     */
    WT_ASSERT_ALWAYS(session, unpack->size != 0 && unpack->size <= WT_ADDR_MAX_COOKIE,
      "%s: on-page ref address cell has unusable length %" PRIu32
      ": ref %p, state %d, cell type %" PRIu8,
      session->dhandle == NULL ? "[no dhandle]" : session->dhandle->name, unpack->size, (void *)ref,
      (int)WT_REF_GET_STATE(ref), unpack->raw);

    WT_TIME_AGGREGATE_COPY(&copy->ta, &unpack->ta);

    switch (unpack->raw) {
    case WT_CELL_ADDR_INT:
        copy->type = WT_ADDR_INT;
        break;
    case WT_CELL_ADDR_LEAF:
        copy->type = WT_ADDR_LEAF;
        break;
    case WT_CELL_ADDR_DEL:
        /* Copy out any fast-truncate information. */
        copy->del_set = true;
        if (F_ISSET(page->dsk, WT_PAGE_FT_UPDATE))
            copy->del = unpack->page_del;
        else {
            /* It's a legacy page; create default delete information. */
            copy->del.txnid = WT_TXN_NONE;
            copy->del.pg_del_start_ts = copy->del.pg_del_durable_ts = WT_TS_NONE;
            copy->del.prepare_state = 0;
            copy->del.committed = true;
        }
        /* FALLTHROUGH */
    case WT_CELL_ADDR_LEAF_NO:
        copy->type = WT_ADDR_LEAF_NO;
        break;
    }
    memcpy(copy->addr, unpack->data, copy->size = (uint8_t)unpack->size);
    return (true);
}

/*
 * __wt_get_page_modify_ta --
 *     Returns the page modify stop time aggregate information if exists.
 */
static inline bool
__wt_get_page_modify_ta(WT_SESSION_IMPL *session, WT_PAGE *page, WT_TIME_AGGREGATE **ta)
{
    WT_ASSERT_ALWAYS(session, __wt_session_gen(session, WT_GEN_SPLIT) != 0,
      "Any thread accessing ref address must hold a valid split generation");

    /* If NULL, there is no information. */
    if (page->modify == NULL)
        return (false);

    if (page->modify->stop_ta == NULL)
        return (false);

    WT_READ_ONCE(*ta, page->modify->stop_ta);
    return (*ta != NULL);
}

/*
 * __wt_ref_block_free --
 *     Free the on-disk block for a reference and clear the address. A disaggregated block is only
 *     freed when asked for, the page id is otherwise reused by the next write. When the block
 *     survives and the caller has written a full page image, the delta chain it headed is obsolete
 *     and its cumulative size stops counting toward the tree.
 */
static WT_INLINE int
__wt_ref_block_free(
  WT_SESSION_IMPL *session, WT_REF *ref, bool disagg_free_block, bool disagg_delta_chain_end)
{
    WT_ADDR_COPY addr;
    WT_DECL_RET;

    WT_ENTER_GENERATION(session, WT_GEN_SPLIT);
    if (!__wt_ref_addr_copy(session, ref, &addr))
        goto err;

    if (!F_ISSET(S2BT(session), WT_BTREE_DISAGGREGATED))
        WT_ERR(__wt_btree_block_free(session, addr.addr, addr.size));
    else if (disagg_free_block) {
        WT_ERR(__wt_btree_block_free(session, addr.addr, addr.size));
        if (ref->page != NULL && ref->page->disagg_info != NULL)
            ref->page->disagg_info->block_meta.page_id = WT_BLOCK_INVALID_PAGE_ID;
    }

    /* Clear the address (so we don't free it twice). */
    __wt_ref_addr_free(session, ref);

err:
    /*
     * The chain is tracked against the page id in the shared store, so obsolete it whenever the
     * page id survives, including for a page rebuilt in memory that carries a page id but no local
     * address. Only adjust the accounting once nothing can fail.
     */
    if (ret == 0 && !disagg_free_block && disagg_delta_chain_end && ref->page != NULL &&
      ref->page->disagg_info != NULL &&
      ref->page->disagg_info->block_meta.page_id != WT_BLOCK_INVALID_PAGE_ID)
        __wt_block_disagg_decrease_size(
          session, ref->page->disagg_info->block_meta.cumulative_size);

    WT_LEAVE_GENERATION(session, WT_GEN_SPLIT);
    return (ret);
}

/*
 * __wt_page_del_visible_all --
 *     Check if a truncate operation is visible to everyone and the data under it is obsolete.
 */
static WT_INLINE bool
__wt_page_del_visible_all(WT_SESSION_IMPL *session, WT_PAGE_DELETED *page_del, bool hide_prepared)
{
    uint8_t prepare_state;

    /*
     * Like other visible_all checks, use the durable timestamp to avoid complications: there is
     * potentially a window where a prepared and committed transaction can be visible but not yet
     * durable, and in that window the changes under it are not obsolete yet.
     *
     * The hide_prepared argument causes prepared but not committed transactions to be treated as
     * invisible. (Apparently prepared and uncommitted transactions can be visible_all, but we need
     * to not see them in some cases; for example, prepared deletions can't exist on disk because
     * the on-disk format doesn't have space for the extra "I'm prepared" bit, so we avoid seeing
     * them in reconciliation. Similarly, we can't skip over a page just because a transaction has
     * deleted it and prepared; only committed transactions are suitable.)
     *
     * In all cases, the ref owning the page_deleted structure should be locked and its pre-lock
     * state should be WT_REF_DELETED. This prevents the page from being instantiated while we look
     * at it, and locks out other operations that might simultaneously discard the structure (either
     * after checking visibility, or because its transaction aborted).
     */

    /* If the page delete info is NULL, the deletion was previously found to be globally visible. */
    if (page_del == NULL)
        return (true);

    /* We discard page_del on transaction abort, so should never see an aborted one. */
    WT_ASSERT(session, page_del->txnid != WT_TXN_ABORTED);

    if (hide_prepared) {
        WT_ACQUIRE_READ_WITH_BARRIER(prepare_state, page_del->prepare_state);
        if (__wt_prepare_state_unresolved(prepare_state))
            return (false);
    }

    return (__wt_txn_visible_all(session, page_del->txnid, page_del->pg_del_durable_ts));
}

/*
 * __wt_page_del_visible --
 *     Return if a truncate operation is visible to the caller. The same considerations apply as in
 *     the visible_all version.
 */
static WT_INLINE bool
__wt_page_del_visible(WT_SESSION_IMPL *session, WT_PAGE_DELETED *page_del, bool hide_prepared)
{
    uint8_t prepare_state;

    /* If the page delete info is NULL, the deletion was previously found to be globally visible. */
    if (page_del == NULL)
        return (true);

    /* We discard page_del on transaction abort, so should never see an aborted one. */
    WT_ASSERT(session, page_del->txnid != WT_TXN_ABORTED);

    if (hide_prepared) {
        WT_ACQUIRE_READ_WITH_BARRIER(prepare_state, page_del->prepare_state);
        if (__wt_prepare_state_unresolved(prepare_state))
            return (false);
    }

    return (__wt_txn_visible(
      session, page_del->txnid, page_del->pg_del_start_ts, page_del->pg_del_durable_ts));
}

/*
 * __wt_page_del_committed_set --
 *     Return if a truncate operation is resolved. (Since truncations that abort are removed
 *     immediately, "resolved" and "committed" are equivalent here.) The caller should have already
 *     locked the ref and confirmed that the ref's previous state was WT_REF_DELETED. The page_del
 *     argument should be the ref's page_del member. This function should only be used for pages in
 *     WT_REF_DELETED state. For deleted pages that have been instantiated in memory, the update
 *     list in the page modify structure should be checked instead, as the page_del structure might
 *     have been discarded already. (The update list is non-null if the transaction is unresolved.)
 */
static WT_INLINE bool
__wt_page_del_committed_set(WT_PAGE_DELETED *page_del)
{
    /*
     * There are two possible cases: either page_del is NULL (in which case the deletion is globally
     * visible and must have been committed) or it is not, in which case page_del->committed tells
     * us what we want to know.
     */

    if (page_del == NULL)
        return (true);

    return (__wt_tsan_suppress_load_bool(&page_del->committed));
}

/*
 * __wt_btree_syncing_by_other_sessions --
 *     Returns true if the session's current btree is being synced, but not by the current session.
 */
static WT_INLINE bool
__wt_btree_syncing_by_other_sessions(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;

    btree = S2BT(session);

    return (WT_BTREE_SYNCING(btree) && !WT_SESSION_BTREE_SYNC(session));
}

/*
 * __wt_leaf_page_can_split --
 *     Check whether a page can be split in memory.
 */
static WT_INLINE bool
__wt_leaf_page_can_split(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_BTREE *btree;
    WT_INSERT *ins;
    WT_INSERT_HEAD *ins_head;
    size_t size, mem_split_threshold;
    int count;

    btree = S2BT(session);

    /*
     * Checkpoints can't do in-memory splits in the tree they are walking: that can lead to
     * corruption when the parent internal page is updated.
     */
    if (WT_SESSION_BTREE_SYNC(session))
        return (false);

    /*
     * Only split a page once, otherwise workloads that update in the middle of the page could
     * continually split without benefit.
     */
    if (F_ISSET_ATOMIC_16(page, WT_PAGE_SPLIT_INSERT))
        return (false);

    /*
     * Check for pages with append-only workloads. A common application pattern is to have multiple
     * threads frantically appending to the tree. We want to reconcile and evict this page, but we'd
     * like to do it without making the appending threads wait. See if it's worth doing a split to
     * let the threads continue before doing eviction.
     *
     * Ignore anything other than large, dirty leaf pages. We depend on the page being dirty for
     * correctness (the page must be reconciled again before being evicted after the split,
     * information from a previous reconciliation will be wrong, so we can't evict immediately).
     */
    if (__wt_atomic_load_size_relaxed(&page->memory_footprint) < btree->splitmempage)
        return (false);
    if (WT_PAGE_IS_INTERNAL(page))
        return (false);
    if (!__wt_page_is_modified(page))
        return (false);

    /*
     * There is no point doing an in-memory split unless there is a lot of data in the last skiplist
     * on the page. Split if there are enough items and the skiplist does not fit within a single
     * disk page.
     */
    ins_head = page->type == WT_PAGE_ROW_LEAF ?
      (page->entries == 0 ? WT_ROW_INSERT_SMALLEST(page) :
                            WT_ROW_INSERT_SLOT(page, page->entries - 1)) :
      WT_COL_APPEND(page);
    if (ins_head == NULL)
        return (false);

/*
 * In the extreme case, where the page is much larger than the maximum size, split as soon as there
 * are 5 items on the page.
 */
#define WT_MAX_SPLIT_COUNT 5
    if (__wt_atomic_load_size_relaxed(&page->memory_footprint) > (size_t)btree->maxleafpage * 2) {
        for (count = 0, ins = ins_head->head[0]; ins != NULL; ins = ins->next[0]) {
            if (++count < WT_MAX_SPLIT_COUNT)
                continue;

            WT_STAT_CONN_DSRC_INCR(session, cache_inmem_splittable);
            return (true);
        }

        return (false);
    }

/*
 * Rather than scanning the whole list, walk a higher level, which gives a sample of the items -- at
 * level 0 we have all the items, at level 1 we have 1/4 and at level 2 we have 1/16th. If we see
 * more than 30 items and more data than would fit in a disk page, split.
 */
#define WT_MIN_SPLIT_DEPTH 2
#define WT_MIN_SPLIT_COUNT 30
#define WT_MIN_SPLIT_MULTIPLIER 16 /* At level 2, we see 1/16th entries */

    for (count = 0, size = 0, ins = ins_head->head[WT_MIN_SPLIT_DEPTH]; ins != NULL;
      ins = ins->next[WT_MIN_SPLIT_DEPTH]) {
        count += WT_MIN_SPLIT_MULTIPLIER;
        size += WT_MIN_SPLIT_MULTIPLIER * (WT_INSERT_KEY_SIZE(ins) + WT_UPDATE_MEMSIZE(ins->upd));

        /*
         * Account for the case where the maximum in-memory page size is configured to be smaller
         * than the maximum on-disk page size. Even with that configuration it is beneficial to be
         * able to in-memory split for append workloads, and allow the reconciliation to happen in a
         * background thread.
         */
        mem_split_threshold = (size_t)WT_MIN(btree->maxleafpage, btree->splitmempage);
        if (count > WT_MIN_SPLIT_COUNT && size > mem_split_threshold) {
            WT_STAT_CONN_DSRC_INCR(session, cache_inmem_splittable);
            return (true);
        }
    }
    return (false);
}

/*
 * __wt_page_evict_retry --
 *     Avoid busy-spinning attempting to evict the same page all the time.
 */
static WT_INLINE bool
__wt_page_evict_retry(WT_SESSION_IMPL *session, WT_PAGE *page)
{
    WT_PAGE_MODIFY *mod;
    WT_TXN_GLOBAL *txn_global;
    wt_timestamp_t pinned_ts;

    txn_global = &S2C(session)->txn_global;

    /*
     * If the page hasn't been through one round of update/restore, give it a try.
     */
    if ((mod = page->modify) == NULL || !FLD_ISSET(mod->restore_state, WT_PAGE_RS_RESTORED))
        return (true);

    /*
     * Retry if a reasonable amount of eviction time has passed, the choice of 5 eviction passes as
     * a reasonable amount of time is currently pretty arbitrary.
     */
    if (__wt_evict_aggressive(session) ||
      mod->rec_evict_attempt_pass_gen + 5 <
        __wt_atomic_load_uint64_relaxed(&S2C(session)->evict->evict_pass_gen))
        return (true);

    /* Retry if the global transaction state has moved forward. */
    if (__wt_atomic_load_uint64_v_relaxed(&txn_global->current) ==
        __wt_atomic_load_uint64_v_relaxed(&txn_global->oldest_id) ||
      mod->rec_evict_attempt_oldest_id != __wt_txn_oldest_id(session))
        return (true);

    /*
     * It is possible that we have not started using the timestamps just yet. So, check for the last
     * time we evicted only if there is a timestamp set.
     */
    if (mod->rec_evict_attempt_pinned_ts != WT_TS_NONE) {
        __wt_txn_pinned_timestamp(session, &pinned_ts);
        if (pinned_ts > mod->rec_evict_attempt_pinned_ts)
            return (true);
    }

    return (false);
}

/*
 * __wt_materialization_check --
 *     Check if the record LSN max is behind the materialization frontier.
 */
static WT_INLINE bool
__wt_materialization_check(WT_SESSION_IMPL *session, uint64_t rec_lsn_max)
{
    WT_DISAGGREGATED_STORAGE *disagg;
    uint64_t last_materialized_lsn;

    /*
     * Pages that haven't been written back can be evicted. This will lead to them being reconciled
     * and retained, not actually evicted.
     */
    if (rec_lsn_max == WT_DISAGG_LSN_NONE)
        return (true);

    disagg = &S2C(session)->disaggregated_storage;
    last_materialized_lsn = __wt_atomic_load_uint64_acquire(&disagg->last_materialized_lsn);
    if (last_materialized_lsn == WT_DISAGG_LSN_NONE)
        return (true);

    if (rec_lsn_max > last_materialized_lsn) {
        __wt_verbose_debug1(session, WT_VERB_EVICTION,
          "The max lsn (%" PRIu64 ") is ahead of the last materialized lsn (%" PRIu64 ")",
          rec_lsn_max, last_materialized_lsn);
        return (false);
    }

    return (true);
}

/*
 * __wt_btree_can_discard --
 *     Check if a btree can be discarded based on the materialization frontier.
 */
static WT_INLINE bool
__wt_btree_can_discard(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    uint64_t rec_lsn_max;

    btree = S2BT(session);
    conn = S2C(session);

    if (!F_ISSET(btree, WT_BTREE_DISAGGREGATED))
        return (true);

    if (!__wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader))
        return (true);

    rec_lsn_max = __wt_atomic_load_uint64_relaxed(&btree->rec_lsn_max);

    return (__wt_materialization_check(session, rec_lsn_max));
}

/*
 * __wt_btree_disagg_checkpointed --
 *     Return true when a disaggregated btree has been visited by the current global checkpoint and
 *     that checkpoint is still running. While this holds, every modified page in the btree belongs
 *     to the next checkpoint and cannot be evicted.
 */
static WT_INLINE bool
__wt_btree_disagg_checkpointed(WT_SESSION_IMPL *session, WT_BTREE *btree)
{
    return (F_ISSET(btree, WT_BTREE_DISAGGREGATED) &&
      __wt_atomic_load_uint64_acquire(&btree->checkpoint_gen) ==
        __wt_gen(session, WT_GEN_CHECKPOINT) &&
      __wt_atomic_load_bool_v_acquire(&S2C(session)->txn_global.checkpoint_running));
}

/*
 * __wt_btree_advance_ingest_max --
 *     Advance an ingest btree's upper bound on the durable timestamps it holds. Sweep uses the
 *     bound we calculate to decide when the whole ingest table is redundant relative to the stable
 *     table from the last checkpoint. The bound only ever advances.
 */
static WT_INLINE void
__wt_btree_advance_ingest_max(WT_BTREE *btree, wt_timestamp_t durable_ts)
{
    wt_timestamp_t cur, target;

    if (durable_ts == WT_TS_NONE)
        return;

    /*
     * We track the exact maximum durable timestamp. Correct for any timestamp scheme and sweeps as
     * promptly as possible, but every advancing commit does a compare-and-swap, so it may show
     * contention on highly concurrent workloads, especially those that stress a small number of
     * btrees.
     */
    target = durable_ts;

    cur = __wt_atomic_load_uint64_relaxed(&btree->max_ingest_write_ts);
    while (cur < target) {
        if (__wt_atomic_cas_uint64(&btree->max_ingest_write_ts, cur, target))
            break;
        cur = __wt_atomic_load_uint64_relaxed(&btree->max_ingest_write_ts);
    }
}

/*
 * __wt_btree_update_unpublished_min --
 *     Update an unpublished btree's lower bound on the durable timestamps it holds. We use this to
 *     detect if the btree holds any stable data while the btree is still unpublished, which would
 *     be an API violation.
 */
static WT_INLINE void
__wt_btree_update_unpublished_min(WT_BTREE *btree, wt_timestamp_t durable_ts)
{
    wt_timestamp_t cur, target;

    if (durable_ts == WT_TS_NONE)
        return;

    target = durable_ts;
    cur = __wt_atomic_load_uint64_relaxed(&btree->min_unpublished_durable_ts);
    while (cur == WT_TS_NONE || cur > target) {
        if (__wt_atomic_cas_uint64(&btree->min_unpublished_durable_ts, cur, target))
            break;
        cur = __wt_atomic_load_uint64_relaxed(&btree->min_unpublished_durable_ts);
    }
}

/*
 * __wt_page_can_evict --
 *     Check whether a page can be evicted.
 */
static WT_INLINE bool
__wt_page_can_evict(WT_SESSION_IMPL *session, WT_REF *ref, bool *inmem_splitp)
{
    WT_BTREE *btree;
    WT_PAGE *page;
    WT_PAGE_MODIFY *mod;
    bool modified;

    if (inmem_splitp != NULL)
        *inmem_splitp = false;

    btree = S2BT(session);
    page = ref->page;
    mod = page->modify;

    /*
     * We cannot evict the page in the prefetch queue. Eviction may split the page and free the ref.
     * The prefetch thread would crash if it sees a freed ref.
     */
    if (F_ISSET_ATOMIC_8(ref, WT_REF_FLAG_PREFETCH)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_prefetched);
        return (false);
    }

    /*
     * Check we are not evicting an accessible internal page with an active split generation.
     *
     * If a split created new internal pages, those newly created internal pages cannot be evicted
     * until all threads are known to have exited the original parent page's index, because evicting
     * an internal page discards its WT_REF array, and a thread traversing the original parent page
     * index might see a freed WT_REF.
     *
     * There are two special cases where we know this is safe:
     *
     * 1. WT_DHANDLE_DEAD: The handle is dead, so no readers can be looking at an old index.
     *
     * 2. WT_DHANDLE_EXCLUSIVE: The session has exclusive access to the dhandle. This means no other
     *    sessions can access this btree, so there cannot be any concurrent traversals using old
     * page indexes. This is critical for operations (e.g., ALTER) that need to evict internal pages
     *    while holding exclusive access.
     *
     *    This check is necessary because __wt_gen_active() checks split generation across all
     *    sessions globally, without distinguishing which btree each session is operating on.
     * Without the WT_DHANDLE_EXCLUSIVE check, a session traversing btree A could incorrectly block
     *    eviction of internal pages in btree B during an exclusive operation. The exclusive access
     *    guarantee ensures that no other sessions can be traversing this specific btree, making it
     *    safe to skip the split generation check.
     *
     * This gate runs before the WT_BTREE_READONLY shortcut because read-only status is a property
     * of the local btree, while split-generation safety is a global invariant about reader activity
     * on this page's index across all sessions.
     */
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL) &&
      !F_ISSET(session->dhandle, WT_DHANDLE_DEAD | WT_DHANDLE_EXCLUSIVE) &&
      __wt_gen_active(session, WT_GEN_SPLIT, page->pg_intl_split_gen)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_internal_page_split);
        return (false);
    }

    /* An outdated btree's pages are discarded rather than written, so they are always evictable. */
    if (F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY) || __wt_btree_is_outdated_disagg(session))
        return (true);

    /*
     * Pages without modify structures can always be evicted as long as they were created via a read
     * from the underlying storage. If they were created via a scrub eviction in disaggregated
     * storage they need to be retained until they are available to be read back from the storage
     * service. Note that dirty pages can be "evicted" in front of the materialization frontier - it
     * is OK for their content to be written back to stable storage and other in-memory transitions
     * to happen, as long as their equivalent content remains in cache until the materialization
     * frontier is satisfied.
     */
    if (mod == NULL) {
        if (page->disagg_info == NULL)
            return (true);
        else if (__wt_materialization_check(session, page->disagg_info->rec_lsn_max))
            return (true);
        else {
            WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_materialization);
            return (false);
        }
    }

    /*
     * Check the fast-truncate information. Pages with an uncommitted truncate cannot be evicted.
     *
     * Because the page is in memory, we look at mod.inst_updates. If it's not NULL, that means the
     * truncate operation isn't committed.
     *
     * The list of updates in mod.inst_updates will be discarded when the transaction they belong to
     * is resolved.
     *
     * Note that we are not using __wt_page_del_committed here because (a) examining the page_del
     * structure requires locking the ref, and (b) once in memory the page_del structure only
     * remains until a reconciliation writes a new image of the page, and nothing prevents that from
     * occurring before the transaction commits.
     */
    if (mod->inst_updates != NULL) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_uncommitted_truncate);
        return (false);
    }

    /*
     * We can't split or evict multiblock row-store pages where the parent's key for the page is an
     * overflow item, because the split into the parent frees the backing blocks for no-longer-used
     * overflow keys, which will corrupt the checkpoint's block management. (This is only for
     * historical tables, reconciliation no longer writes overflow cookies on internal pages, no
     * matter the size of the key.)
     */
    if (__wt_btree_syncing_by_other_sessions(session) &&
      F_ISSET_ATOMIC_16(
        (WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home), WT_PAGE_INTL_OVERFLOW_KEYS)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_overflow_keys);
        return (false);
    }

    /*
     * Check for in-memory splits before other eviction tests. If the page should split in-memory,
     * return success immediately and skip more detailed eviction tests. We don't need further tests
     * since the page won't be written or discarded from the cache.
     */
    if (__wt_leaf_page_can_split(session, page)) {
        if (inmem_splitp != NULL)
            *inmem_splitp = true;
        return (true);
    }

    modified = __wt_page_is_modified(page);

    /*
     * Clean pages that are in front of the materialization check should not proceed to eviction:
     * they would be discarded without reconciliation, which is unsafe. Pages with a retained disk
     * image are exempt because eviction re-instantiates them in cache rather than discarding.
     */
    if (!modified && page->disagg_info != NULL && !__wt_page_evict_swap(page) &&
      !__wt_materialization_check(session, page->disagg_info->rec_lsn_max)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_materialization);
        return (false);
    }

    /*
     * If the file is being checkpointed, other threads can't evict dirty pages: if a page is
     * written and the previous version freed, that previous version might be referenced by an
     * internal page already written in the checkpoint, leaving the checkpoint inconsistent.
     */
    if (modified && __wt_btree_syncing_by_other_sessions(session)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_checkpoint);
        return (false);
    }

    /*
     * Don't evict dirty internal pages for disaggregated storage. They cannot be recreated
     * in-memory and it will not reduce cache usage.
     */
    if (modified && page->disagg_info != NULL && F_ISSET(ref, WT_REF_FLAG_INTERNAL)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_disagg_dirty_internal_page);
        return (false);
    }

    /*
     * Don't evict the disaggregated page that should belong to the next checkpoint.
     *
     * It is safe to evict when checkpoint is not running because we have opened a new checkpoint
     * before we set the checkpoint running flag to false.
     */
    if (modified && !WT_SESSION_BTREE_SYNC(session) &&
      __wt_btree_disagg_checkpointed(session, btree)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_disagg_next_checkpoint);
        return (false);
    }

    /* If the metadata page is clean but has modifications that appear too new to evict, skip it. */
    if (WT_IS_ANY_METADATA(btree->dhandle) && !modified &&
      !__wt_txn_visible_all(session, mod->rec_max_txn, mod->rec_max_timestamp)) {
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_recently_modified);
        return (false);
    }

    return (true);
}

/*
 * __wt_page_release --
 *     Release a reference to a page.
 */
static WT_INLINE int
__wt_page_release(WT_SESSION_IMPL *session, WT_REF *ref, uint32_t flags)
{
    WT_BTREE *btree;
    WT_DECL_RET;
    bool inmem_split;

    btree = S2BT(session);

    /*
     * Discard our hazard pointer. Ignore pages we don't have and the root page, which sticks in
     * memory, regardless.
     */
    if (ref == NULL || ref->page == NULL || __wt_ref_is_root(ref))
        return (0);

    /*
     * If hazard pointers aren't necessary for this file, we can't be evicting, we're done.
     */
    if (F_ISSET(btree, WT_BTREE_NO_EVICT))
        return (0);

    /*
     * If the session is configured with the release_evict_pages debug option, we will attempt to
     * evict the pages when they are no longer needed, unless eviction is disabled for the tree.
     */
    if (F_ISSET(session, WT_SESSION_DEBUG_RELEASE_EVICT) && __wt_btree_eviction_enabled(btree)) {
        WT_TRET_BUSY_OK(__wt_page_release_evict(session, ref, flags));
        return (0);
    }

    if (__wt_evict_page_soon_check(session, ref, &inmem_split)) {
        /*
         * If the operation has disabled eviction or splitting, or the session is preventing from
         * reconciling, then just queue the page for urgent eviction. Otherwise, attempt to release
         * and evict it.
         */
        if (LF_ISSET(WT_READ_NO_EVICT) ||
          (inmem_split ? LF_ISSET(WT_READ_NO_SPLIT) : F_ISSET(session, WT_SESSION_NO_RECONCILE)))
            WT_IGNORE_RET(__wt_evict_page_urgent(session, ref));
        else {
            WT_RET_BUSY_OK(__wt_page_release_evict(session, ref, flags));
            return (0);
        }
    } else if (!LF_ISSET(WT_READ_NO_EVICT) && __wt_btree_eviction_enabled(btree) &&
      !F_ISSET(session, WT_SESSION_NO_RECONCILE) && __wt_page_evict_swap(ref->page)) {
        WT_RET_BUSY_OK(__wt_page_release_evict(session, ref, flags));
        return (0);
    }

    return (__wt_hazard_clear(session, ref));
}

/*
 * __wt_skip_choose_depth --
 *     Randomly choose a depth for a skiplist insert.
 */
static WT_INLINE u_int
__wt_skip_choose_depth(WT_SESSION_IMPL *session)
{
    u_int depth, probability;

    probability = WT_SKIP_PROBABILITY;
#ifdef HAVE_DIAGNOSTIC
    /* Go from 1/4 chance of having a link to the next element to ~90%. */
    if (FLD_ISSET(S2C(session)->debug.flags, WT_CONN_DEBUG_STRESS_SKIPLIST))
        probability = 0xe6666665; /* ~90% of the value of uint32 max. */
#endif

    for (depth = 1; depth < WT_SKIP_MAXDEPTH && __wt_random(&session->rnd_skiplist) < probability;
      depth++)
        ;
    return (depth);
}

/*
 * __wt_split_descent_race --
 *     Return if we raced with an internal page split when descending the tree.
 */
static WT_INLINE bool
__wt_split_descent_race(WT_SESSION_IMPL *session, WT_REF *ref, WT_PAGE_INDEX *saved_pindex)
{
    WT_PAGE_INDEX *pindex;

    /* No test when starting the descent (there's no home to check). */
    if (__wt_ref_is_root(ref))
        return (false);

    /*
     * A place to hang this comment...
     *
     * There's a page-split race when we walk the tree: if we're splitting
     * an internal page into its parent, we update the parent's page index
     * before updating the split page's page index, and it's not an atomic
     * update. A thread can read the parent page's original page index and
     * then read the split page's replacement index.
     *
     * For example, imagine a search descending the tree.
     *
     * Because internal page splits work by truncating the original page to
     * the initial part of the original page, the result of this race is we
     * will have a search key that points past the end of the current page.
     * This is only an issue when we search past the end of the page, if we
     * find a WT_REF in the page with the namespace we're searching for, we
     * don't care if the WT_REF moved or not while we were searching, we
     * have the correct page.
     *
     * For example, imagine an internal page with 3 child pages, with the
     * namespaces a-f, g-h and i-j; the first child page splits. The parent
     * starts out with the following page-index:
     *
     *	| ... | a | g | i | ... |
     *
     * which changes to this:
     *
     *	| ... | a | c | e | g | i | ... |
     *
     * The child starts out with the following page-index:
     *
     *	| a | b | c | d | e | f |
     *
     * which changes to this:
     *
     *	| a | b |
     *
     * The thread searches the original parent page index for the key "cat",
     * it couples to the "a" child page; if it uses the replacement child
     * page index, it will search past the end of the page and couple to the
     * "b" page, which is wrong.
     *
     * To detect the problem, we remember the parent page's page index used
     * to descend the tree. Whenever we search past the end of a page, we
     * check to see if the parent's page index has changed since our use of
     * it during descent. As the problem only appears if we read the split
     * page's replacement index, the parent page's index must already have
     * changed, ensuring we detect the problem.
     *
     * It's possible for the opposite race to happen (a thread could read
     * the parent page's replacement page index and then read the split
     * page's original index). This isn't a problem because internal splits
     * work by truncating the split page, so the split page search is for
     * content the split page retains after the split, and we ignore this
     * race.
     *
     * This code is a general purpose check for a descent race and we call
     * it in other cases, for example, a cursor traversing backwards through
     * the tree.
     *
     * Presumably we acquired a page index on the child page before calling
     * this code, don't re-order that acquisition with this check.
     */
    WT_COMPILER_BARRIER();
    WT_INTL_INDEX_GET(session, (WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home), pindex);
    return (pindex != saved_pindex);
}

/*
 * __wt_page_swap_func --
 *     Swap one page's hazard pointer for another one when hazard pointer coupling up/down the tree.
 */
static WT_INLINE int
__wt_page_swap_func(WT_SESSION_IMPL *session, WT_REF *held, WT_REF *want, uint32_t flags
#ifdef HAVE_DIAGNOSTIC
  ,
  const char *func, int line
#endif
)
{
    WT_DECL_RET;
    bool acquired;

    /*
     * This function is here to simplify the error handling during hazard pointer coupling so we
     * never leave a hazard pointer dangling. The assumption is we're holding a hazard pointer on
     * "held", and want to acquire a hazard pointer on "want", releasing the hazard pointer on
     * "held" when we're done.
     *
     * When walking the tree, we sometimes swap to the same page. Fast-path that to avoid thinking
     * about error handling.
     */
    if (held == want)
        return (0);

    /* Get the wanted page. */
    ret = __wt_page_in_func(session, want, flags
#ifdef HAVE_DIAGNOSTIC
      ,
      func, line
#endif
    );

    /*
     * Expected failures: page not found or restart. Our callers list the errors they're expecting
     * to handle.
     */
    if (LF_ISSET(WT_READ_NOTFOUND_OK) && ret == WT_NOTFOUND)
        return (WT_NOTFOUND);
    if (LF_ISSET(WT_READ_RESTART_OK) && ret == WT_RESTART)
        return (WT_RESTART);
    /*
     * Skip-on-corrupt: treat corrupt pages as expected and return without releasing the page to
     * advance to the next sibling.
     */
    if (ret == WT_ERROR && WT_READ_SKIP_CORRUPT_HIT(session, flags))
        return (ret);

    /* Discard the original held page on either success or error. */
    acquired = ret == 0;
    WT_TRET(__wt_page_release(session, held, flags));

    /* Fast-path expected success. */
    if (ret == 0)
        return (0);

    /*
     * If there was an error at any point that our caller isn't prepared to handle, discard any page
     * we acquired.
     */
    if (acquired)
        WT_TRET(__wt_page_release(session, want, flags));

    /*
     * If we're returning an error, don't let it be one our caller expects to handle as returned by
     * page-in: the expectation includes the held page not having been released, and that's not the
     * case.
     */
    if (LF_ISSET(WT_READ_NOTFOUND_OK) && ret == WT_NOTFOUND)
        WT_RET_MSG(session, EINVAL, "page-release WT_NOTFOUND error mapped to EINVAL");
    if (LF_ISSET(WT_READ_RESTART_OK) && ret == WT_RESTART)
        WT_RET_MSG(session, EINVAL, "page-release WT_RESTART error mapped to EINVAL");

    return (ret);
}

/*
 * __wt_btcur_bounds_early_exit --
 *     Performs bound comparison to check if the key is within bounds, if not, increment the
 *     appropriate stat, early exit, and return WT_NOTFOUND.
 */
static WT_INLINE int
__wt_btcur_bounds_early_exit(
  WT_SESSION_IMPL *session, WT_CURSOR_BTREE *cbt, bool next, bool *key_out_of_boundsp)
{
    uint64_t bound_flag;

    bound_flag = next ? WT_CURSTD_BOUND_UPPER : WT_CURSTD_BOUND_LOWER;

    if (!WT_CURSOR_BOUNDS_SET(&cbt->iface))
        return (0);
    if (!F_ISSET((&cbt->iface), bound_flag))
        return (0);

    WT_RET(__wt_compare_bounds(
      session, &cbt->iface, &cbt->iface.key, cbt->recno, next, key_out_of_boundsp));

    if (*key_out_of_boundsp)
        return (WT_NOTFOUND);

    return (0);
}

/*
 * __wt_btcur_skip_internal_page_read_only --
 *     Return whether an in-memory internal page of a read-only btree can be skipped.
 */
static WT_INLINE bool
__wt_btcur_skip_internal_page_read_only(WT_SESSION_IMPL *session, WT_REF *ref)
{
    WT_ADDR_COPY addr;

    /*
     * Only a checkpoint cursor tree or a stable checkpoint handle is immutable. On a writable tree
     * a child can change without dirtying its parent, which leaves the parent's aggregate stale.
     */
    if (!F_ISSET_ATOMIC_32(S2BT(session), WT_BTREE_READONLY))
        return (false);

    if (!WT_READING_CHECKPOINT(session) &&
      __wt_dhandle_shared_btree_kind(session->dhandle) != WT_SHARED_BTREE_CHECKPOINT)
        return (false);

    if (!__wt_ref_addr_copy(session, ref, &addr))
        return (false);

    return ((addr.del_set && __wt_page_del_visible(session, &addr.del, true)) ||
      (WT_TIME_AGGREGATE_HAS_STOP(&addr.ta) && !addr.ta.prepare &&
        __wt_txn_snap_min_visible(session, addr.ta.newest_stop_txn, addr.ta.newest_stop_ts,
          addr.ta.newest_stop_durable_ts)));
}

/*
 * __wt_btcur_skip_page_inc --
 *     Count a skipped deleted page as internal or leaf.
 */
static WT_INLINE void
__wt_btcur_skip_page_inc(WT_REF *ref, WT_PAGE_WALK_SKIP_STATS *walk_skip_stats, bool inmem_internal)
{
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL)) {
        if (inmem_internal)
            walk_skip_stats->total_read_only_del_internal_pages_skipped++;
        else
            walk_skip_stats->total_ondisk_del_internal_pages_skipped++;
    } else
        walk_skip_stats->total_del_leaf_pages_skipped++;
}

/*
 * __wt_btcur_skip_page --
 *     Return if the cursor is pointing to a page with deleted records and can be skipped for cursor
 *     traversal.
 */
static WT_INLINE int
__wt_btcur_skip_page(
  WT_SESSION_IMPL *session, WT_REF *ref, void *context, bool visible_all, bool *skipp)
{
    WT_ADDR_COPY addr;
    WT_PAGE_WALK_SKIP_STATS *walk_skip_stats;
    WT_REF_STATE previous_state;
    WT_TIME_AGGREGATE *ta;
    uint64_t sleep_usecs, yield_count;
    bool clean_page;

    WT_UNUSED(context);
    WT_UNUSED(visible_all);

    *skipp = false; /* Default to reading */

    walk_skip_stats = (WT_PAGE_WALK_SKIP_STATS *)context;
    ta = NULL;
    clean_page = false;

    /*
     * Trees on the local block manager never skip an internal page. Reading one in is what marks it
     * dirty for the deleted children it references, and the reconciliation that follows is what
     * frees their blocks. The checkpoint cleanup thread is otherwise the only trigger and runs too
     * rarely to bound the space a truncate-heavy workload holds.
     *
     * The btree and ref-type flags are stable without the lock.
     */
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL) && !F_ISSET(S2BT(session), WT_BTREE_DISAGGREGATED))
        return (0);

    /* An internal page of a read-only btree is checked without the lock, its address cannot change.
     */
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL) && WT_REF_GET_STATE(ref) == WT_REF_MEM &&
      __wt_btcur_skip_internal_page_read_only(session, ref)) {
        *skipp = true;
        __wt_btcur_skip_page_inc(ref, walk_skip_stats, true);
        return (0);
    }

    /*
     * Determine if all records on the page have been deleted and all the tombstones are visible to
     * our transaction. If so, we can avoid reading the records on the page and move to the next
     * page.
     *
     * We are making these decisions while holding a lock for the page as checkpoint or eviction can
     * make changes to the data structures (i.e., aggregate timestamps) we are reading.
     *
     * Wait for the lock rather than giving up on the skip: abandoning it does not avoid the wait,
     * it moves the thread into the page-in path, which is more expensive. Back off while waiting
     * rather than yielding on every iteration, which drives kernel CPU under contention.
     */
    for (sleep_usecs = yield_count = 0; WT_REF_TRYLOCK(session, ref, &previous_state) != 0;)
        __wt_spin_backoff(&yield_count, &sleep_usecs);
    if (yield_count != 0)
        ++walk_skip_stats->total_skip_lock_contended;

    /* Only an on-disk internal page goes through the address checks below. */
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL) && previous_state != WT_REF_DISK)
        goto unlock;

    /*
     * Check the fast-truncate information; there are 3 cases:
     *
     * (1) The page is in the WT_REF_DELETED state and page_del is NULL. The page is deleted. This
     *     case is folded into the next because visibility of truncate function handles it.
     * (2) The page is in the WT_REF_DELETED state and page_del is not NULL. The page is deleted
     *     if the truncate operation is visible. Look at page_del; we could use the info from the
     *     address cell below too, but that's slower.
     * (3) The page is in memory and has been instantiated. The delete info from the address cell
     *     will serve for readonly/unmodified pages, and for modified pages we can't skip the page.
     *     (This case is checked further below.)
     *
     * In all cases, make use of the option to hide prepared transactions,
     * as we shouldn't skip pages where the deletion is prepared but not committed.
     */
    if (previous_state == WT_REF_DELETED && __wt_page_del_visible(session, ref->page_del, true)) {
        *skipp = true;
        __wt_btcur_skip_page_inc(ref, walk_skip_stats, false);
        goto unlock;
    }

    if (previous_state == WT_REF_MEM && !__wt_page_is_modified(ref->page))
        clean_page = true;

    /* Look at the disk address, if it exists. */
    if ((previous_state == WT_REF_DISK || clean_page) && __wt_ref_addr_copy(session, ref, &addr)) {
        /* If there's delete information in the disk address, we can use it. */
        if (addr.del_set && __wt_page_del_visible(session, &addr.del, true)) {
            *skipp = true;
            __wt_btcur_skip_page_inc(ref, walk_skip_stats, false);
            goto unlock;
        }

        /*
         * Otherwise, check the timestamp information. We base this decision on the aggregate stop
         * point added to the page during the last reconciliation. Never skip a page with prepared
         * transaction data.
         */
        if (WT_TIME_AGGREGATE_HAS_STOP(&addr.ta) && !addr.ta.prepare &&
          __wt_txn_snap_min_visible(session, addr.ta.newest_stop_txn, addr.ta.newest_stop_ts,
            addr.ta.newest_stop_durable_ts)) {
            *skipp = true;
            __wt_btcur_skip_page_inc(ref, walk_skip_stats, false);
        }
    } else if (clean_page && __wt_get_page_modify_ta(session, ref->page, &ta) && !ta->prepare &&
      __wt_txn_snap_range_visible(session, ta->oldest_stop_txn, ta->newest_stop_txn,
        ta->newest_stop_ts, ta->newest_stop_durable_ts)) {
        /*
         * If the reader can see all of the deleted content, they can skip a deleted clean page.
         * Before determining whether the deleted page is visible, copy the stop time aggregate
         * information pointer because as part of the checkpoint operation, this pointer can be
         * released in parallel.
         *
         * The in-memory page-modify aggregate carries both ends of the stop-transaction range, so
         * use the range visibility check; it skips more pages than the snap_min bound used on the
         * disk-address path, which only has the newest stop transaction.
         */
        *skipp = true;
        walk_skip_stats->total_inmem_del_pages_skipped++;
    }

unlock:
    WT_REF_UNLOCK(ref, previous_state);
    return (0);
}

/*
 * __wt_ref_index_slot --
 *     Return the page's index and slot for a reference.
 */
static WT_INLINE void
__wt_ref_index_slot(WT_SESSION_IMPL *session, WT_REF *ref, WT_PAGE_INDEX **pindexp, uint32_t *slotp)
{
    WT_PAGE_INDEX *pindex;
    WT_REF **p, **start, **stop, **t;
    uint64_t sleep_usecs, yield_count;
    uint32_t entries, slot;

    /*
     * If we don't find our reference, the page split and our home pointer references the wrong
     * page. When internal pages split, their WT_REF structure home values are updated; yield and
     * wait for that to happen.
     */
    for (sleep_usecs = yield_count = 0;;) {
        /*
         * Copy the parent page's index value: the page can split at any time, but the index's value
         * is always valid, even if it's not up-to-date.
         */
        WT_INTL_INDEX_GET(session, (WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home), pindex);
        entries = pindex->entries;

        /*
         * Use the page's reference hint: it should be correct unless there was a split or delete in
         * the parent before our slot. If the hint is wrong, it can be either too big or too small,
         * but often only by a small amount. Search up and down the index starting from the hint.
         *
         * It's not an error for the reference hint to be wrong, it just means the first retrieval
         * (which sets the hint for subsequent retrievals), is slower.
         */
        slot = ref->pindex_hint;
        if (slot >= entries)
            slot = entries - 1;
        if (pindex->index[slot] == ref)
            goto found;
        for (start = &pindex->index[0], stop = &pindex->index[entries - 1],
            p = t = &pindex->index[slot];
          p > start || t < stop;) {
            if (p > start && *--p == ref) {
                slot = (uint32_t)(p - start);
                goto found;
            }
            if (t < stop && *++t == ref) {
                slot = (uint32_t)(t - start);
                goto found;
            }
        }
        /*
         * We failed to get the page index and slot reference, yield before retrying, and if we've
         * yielded enough times, start sleeping so we don't burn CPU to no purpose.
         */
        __wt_spin_backoff(&yield_count, &sleep_usecs);
        WT_STAT_CONN_INCRV(session, page_index_slot_ref_blocked, sleep_usecs);
    }

found:
    WT_ASSERT(session, pindex->index[slot] == ref);
    *pindexp = pindex;
    *slotp = slot;
}

/*
 * __wt_ref_ascend --
 *     Ascend the tree one level. If `pindexp` is not null, fill in both `pindexp` and `slotp`.
 */
static WT_INLINE void
__wt_ref_ascend(WT_SESSION_IMPL *session, WT_REF **refp, WT_PAGE_INDEX **pindexp, uint32_t *slotp)
{
    WT_REF *parent_ref, *ref;

    /*
     * Ref points to the first/last slot on an internal page from which we are ascending the tree,
     * moving to the parent page. This is tricky because the internal page we're on may be splitting
     * into its parent. Find a stable configuration where the page we start from and the page we're
     * moving to are connected. The tree eventually stabilizes into that configuration, keep trying
     * until we succeed.
     */
    for (ref = *refp;;) {
        /*
         * Find our parent slot on the next higher internal page, the slot from which we move to a
         * next/prev slot, checking that we haven't reached the root.
         */
        parent_ref = ((WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home))->pg_intl_parent_ref;
        if (__wt_ref_is_root(parent_ref))
            break;
        if (pindexp)
            __wt_ref_index_slot(session, parent_ref, pindexp, slotp);

        /*
         * There's a split race when a cursor moving forwards through
         * the tree ascends the tree. If we're splitting an internal
         * page into its parent, we move the WT_REF structures and
         * then update the parent's page index before updating the split
         * page's page index, and it's not an atomic update. A thread
         * can read the split page's original page index and then read
         * the parent page's replacement index.
         *
         * This can create a race for next-cursor movements.
         *
         * For example, imagine an internal page with 3 child pages,
         * with the namespaces a-f, g-h and i-j; the first child page
         * splits. The parent starts out with the following page-index:
         *
         *	| ... | a | g | i | ... |
         *
         * which changes to this:
         *
         *	| ... | a | c | e | g | i | ... |
         *
         * The split page starts out with the following page-index:
         *
         *	| a | b | c | d | e | f |
         *
         * Imagine a cursor finishing the 'f' part of the namespace that
         * starts its ascent to the parent's 'a' slot. Then the page
         * splits and the parent page's page index is replaced. If the
         * cursor then searches the parent's replacement page index for
         * the 'a' slot, it finds it and then increments to the slot
         * after the 'a' slot, the 'c' slot, and then it incorrectly
         * repeats its traversal of part of the namespace.
         *
         * This function takes a WT_REF argument which is the page from
         * which we start our ascent. If the parent's slot we find in
         * our search doesn't point to the same page as that initial
         * WT_REF, there's a race and we start over again.
         */
        if ((WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home) == parent_ref->page)
            break;
    }

    *refp = parent_ref;
}

/*
 * __wt_cache_shared_dsk_inmem_incr --
 *     Increment the shared disk in memory cache statistics.
 */
static WT_INLINE void
__wt_cache_shared_dsk_inmem_incr(WT_SESSION_IMPL *session, uint8_t image_type, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    WT_ASSERT(session, size < WT_EXABYTE);
    btree = S2BT(session);
    cache = S2C(session)->cache;

    if (size == 0)
        return;

    bool is_disagg = __wt_conn_is_disagg(session);

    WT_CACHE_INCR(is_disagg, btree, cache, bytes_inmem, size);
    if (WT_PAGE_TYPE_IS_INTERNAL(image_type))
        WT_CACHE_INCR(is_disagg, btree, cache, bytes_internal, size);
}

/*
 * __wt_cache_shared_dsk_inmem_decr --
 *     Decrement the shared disk in memory cache statistics.
 */
static WT_INLINE void
__wt_cache_shared_dsk_inmem_decr(WT_SESSION_IMPL *session, uint8_t image_type, size_t size)
{
    WT_BTREE *btree;
    WT_CACHE *cache;

    WT_ASSERT(session, size < WT_EXABYTE);
    btree = S2BT(session);
    cache = S2C(session)->cache;

    if (size == 0)
        return;

    bool is_disagg = __wt_conn_is_disagg(session);

    WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_inmem, size);
    if (WT_PAGE_TYPE_IS_INTERNAL(image_type))
        WT_CACHE_DECR(session, is_disagg, btree, cache, bytes_internal, size);
}

/*
 * __wt_cache_shared_dsk_bytes_decr --
 *     Account for a shared disk image leaving the cache on its last release.
 */
static WT_INLINE void
__wt_cache_shared_dsk_bytes_decr(WT_SESSION_IMPL *session, uint8_t dsk_type, uint32_t dsk_size)
{
    (void)__wt_atomic_add_uint64_relaxed(&S2C(session)->cache->bytes_evict, dsk_size);
    __wt_cache_shared_dsk_inmem_decr(session, dsk_type, dsk_size);
}

/*
 * __wt_btree_row_leaf_entries_update --
 *     Update the per-btree EWMA of row-store leaf page K/V pair count with a new sample. Uses
 *     alpha=1/16: new_ewma = (15 * old + sample) / 16. Races between threads are tolerated since
 *     the result is approximate. Left untouched at WT_LEAF_STATS_UNKNOWN until a corrective
 *     WT_STAT_TYPE_TREE_WALK sets a real starting value.
 */
static WT_INLINE void
__wt_btree_row_leaf_entries_update(WT_BTREE *btree, uint64_t sample)
{
    uint64_t old;

    old = __wt_atomic_load_uint64_relaxed(&btree->leaf_entry_ewma);
    if (old == WT_LEAF_STATS_UNKNOWN)
        return;
    __wt_atomic_store_uint64_relaxed(
      &btree->leaf_entry_ewma, old == 0 ? sample : (15 * old + sample) / 16);
}
