/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

static int __evict_page_clean_update(WT_SESSION_IMPL *, WT_REF *, uint32_t);
static int __evict_page_dirty_update(WT_SESSION_IMPL *, WT_REF *, uint32_t);
static WTI_EVICT_VICTIM_REASON __evict_page_victim_cache_eligible(
  WT_SESSION_IMPL *, WT_REF *, const WT_PAGE_HEADER **);
static bool __evict_page_victim_cache_reason_per_page(WTI_EVICT_VICTIM_REASON);
static const char *__evict_page_victim_cache_reason_str(WTI_EVICT_VICTIM_REASON);
static int __evict_reconcile(WT_SESSION_IMPL *, WT_REF *, uint32_t, WT_RECONCILE_TIMELINE *);
static int __evict_review(WT_SESSION_IMPL *, WT_REF *, uint32_t, bool *);

/*
 * __evict_exclusive_clear --
 *     Release exclusive access to a page.
 */
static WT_INLINE void
__evict_exclusive_clear(WT_SESSION_IMPL *session, WT_REF *ref, WT_REF_STATE previous_state)
{
    WT_ASSERT(session, WT_REF_GET_STATE(ref) == WT_REF_LOCKED && ref->page != NULL);

    WT_REF_SET_STATE(ref, previous_state);
}

/*
 * __evict_exclusive --
 *     Acquire exclusive access to a page.
 */
static WT_INLINE int
__evict_exclusive(WT_SESSION_IMPL *session, WT_REF *ref)
{
    WT_ASSERT(session, WT_REF_GET_STATE(ref) == WT_REF_LOCKED);

    /*
     * Check for a hazard pointer indicating another thread is using the page, meaning the page
     * cannot be evicted.
     */
    if (__wt_hazard_check(session, ref, NULL) == NULL)
        return (0);

    WT_STAT_CONN_DSRC_INCR(session, cache_eviction_blocked_hazard);
    return (__wt_set_return(session, EBUSY));
}

#define WT_EVICT_STATS_CLEAN 0x01
#define WT_EVICT_STATS_FORCE_HS 0x02
#define WT_EVICT_STATS_SUCCESS 0x04
#define WT_EVICT_STATS_URGENT 0x08

/*
 * Victim Cache Overview
 * ---------------------
 * The Victim Cache is an LRU cache designed to avoid data duplication with WiredTiger's
 * in-memory page cache. Unlike a traditional transparent read-write cache, data enters the
 * Victim Cache only when pages are evicted from WiredTiger's cache. Conversely, when a page
 * is read into or written from WiredTiger's cache, it is removed from the Victim Cache, since
 * it is already present in the main cache.
 *
 * WiredTiger only evicts clean pages from memory. If a page has unwritten data (dirty),
 * it must first be reconciled to produce a clean version before it can be evicted.
 *
 * Only leaf pages are cached; internal pages are not stored in the Victim Cache.
 *
 * Pages are not cached during shutdown, since they will not be needed again.
 *
 * Pages are compressed before being stored in the Victim Cache to reduce memory usage,
 * though this incurs CPU cost.
 *
 * Implementation Note:
 * A page's in-memory representation may differ from its on-disk format. To handle this, we
 * store additional metadata alongside each cached page:
 *   - The original delta length.
 *   - A flag indicating whether to skip address cookie checksum validation when the page is
 *     retrieved from the cache (since the checksum may no longer match the in-memory state).
 */

/*
 * __evict_page_disagg_image --
 *     Return the on-disk-format image that matches the page's current disaggregated block metadata,
 *     or NULL if there is no such image available to cache. The block metadata itself always comes
 *     straight from the page, unconditionally; only the image needs this care, since it is the one
 *     piece that a reconciliation can leave stale.
 *
 * The page's own image matches its metadata only while nothing has reconciled the page since it was
 *     read. Once reconciliation replaces the page with a single new block, the metadata is advanced
 *     to describe that block immediately, but the page's own image is left as it was; clearing a
 *     page's dirty flag on its own does not undo a reconciliation result already sitting on it, so
 *     a page can reach here still carrying such a replacement. Use the replacement's own retained
 *     image in that case, for the same reason a page carrying an unwritten reconciliation result is
 *     re-instantiated from it elsewhere rather than discarded. A page whose reconciliation result
 *     is a split or a deletion, or a replacement whose image was not retained in memory, cannot be
 *     represented by a single cached image at all.
 */
static WT_INLINE const WT_PAGE_HEADER *
__evict_page_disagg_image(WT_PAGE *page)
{
    WT_PAGE_MODIFY *mod = page->modify;

    if (mod == NULL || mod->rec_result == 0)
        return (page->dsk);

    if (mod->rec_result == WT_PM_REC_REPLACE)
        return ((const WT_PAGE_HEADER *)mod->mod_disk_image);

    return (NULL);
}

/*
 * __evict_page_victim_cache_reason_str --
 *     Return a human-readable form of a victim cache eligibility outcome, for verbose logging.
 */
static const char *
__evict_page_victim_cache_reason_str(WTI_EVICT_VICTIM_REASON reason)
{
    /*
     * No default label: a new reason must be named here, and the compiler says so rather than
     * letting it log as an unhelpful "unknown".
     */
    switch (reason) {
    case WTI_EVICT_VICTIM_OK:
        return ("eligible");
    case WTI_EVICT_VICTIM_NOT_DISAGG:
        return ("btree is not disaggregated");
    case WTI_EVICT_VICTIM_CHECKPOINT_CURSOR:
        return ("btree is open under a checkpoint cursor");
    case WTI_EVICT_VICTIM_NO_BLOCK_MANAGER:
        return ("no disaggregated block manager");
    case WTI_EVICT_VICTIM_NO_PAGE_LOG:
        return ("no page log handle able to cache");
    case WTI_EVICT_VICTIM_CACHE_UNAVAILABLE:
        return ("page log cache is unavailable");
    case WTI_EVICT_VICTIM_NOT_LEAF:
        return ("page is not a leaf");
    case WTI_EVICT_VICTIM_NO_DISAGG_INFO:
        return ("page has no disaggregated block metadata");
    case WTI_EVICT_VICTIM_NO_IMAGE:
        return ("no image matches the page's block metadata");
    case WTI_EVICT_VICTIM_INVALID_PAGE_ID:
        return ("block metadata has no valid page id");
    case WTI_EVICT_VICTIM_ROOT:
        return ("page is a root page");
    case WTI_EVICT_VICTIM_COLD_TIER:
        return ("btree is on the cold storage tier");
    case WTI_EVICT_VICTIM_ENCRYPTED:
        return ("btree is encrypted");
    case WTI_EVICT_VICTIM_COUNT:
        break;
    }

    /* Only reachable for a value that is not a reason at all. */
    return ("unknown");
}

/*
 * __evict_page_victim_cache_reason_per_page --
 *     Return whether a reason says something about this particular page, rather than something that
 *     holds for the whole tree or deployment.
 *
 * The eligibility check runs for every page evicted from any tree, disaggregated or not, so a
 *     reason that is fixed for the tree repeats for every page that tree ever evicts: a
 *     non-disaggregated tree would report the same thing on every eviction for the life of the run,
 *     drowning a verbose session in lines that carry no new information. Only the reasons that can
 *     differ between two pages of the same tree, or between two attempts on one page, are worth a
 *     line each. How often each reason fires is a question for statistics rather than for the log.
 */
static bool
__evict_page_victim_cache_reason_per_page(WTI_EVICT_VICTIM_REASON reason)
{
    /* No default label, as with the other switches here: a new reason has to be classified. */
    switch (reason) {
    /* Fixed for the tree or the deployment, so identical for every page of it. */
    case WTI_EVICT_VICTIM_OK:
    case WTI_EVICT_VICTIM_NOT_DISAGG:
    case WTI_EVICT_VICTIM_CHECKPOINT_CURSOR:
    case WTI_EVICT_VICTIM_NO_BLOCK_MANAGER:
    case WTI_EVICT_VICTIM_NO_PAGE_LOG:
    case WTI_EVICT_VICTIM_COLD_TIER:
    case WTI_EVICT_VICTIM_ENCRYPTED:
    case WTI_EVICT_VICTIM_COUNT:
        return (false);

    /* A property of this page, or of the moment this page was tried. */
    case WTI_EVICT_VICTIM_CACHE_UNAVAILABLE:
    case WTI_EVICT_VICTIM_NOT_LEAF:
    case WTI_EVICT_VICTIM_NO_DISAGG_INFO:
    case WTI_EVICT_VICTIM_NO_IMAGE:
    case WTI_EVICT_VICTIM_INVALID_PAGE_ID:
    case WTI_EVICT_VICTIM_ROOT:
        return (true);
    }

    return (false);
}

/*
 * __evict_page_victim_cache_eligible --
 *     Check whether a page is eligible to be put in the victim cache, returning the reason it is
 *     not when it is not. On success, also return the image to cache, resolved here so the caller
 *     does not need to redo the same check.
 */
static WTI_EVICT_VICTIM_REASON
__evict_page_victim_cache_eligible(
  WT_SESSION_IMPL *session, WT_REF *ref, const WT_PAGE_HEADER **diskp)
{
    *diskp = NULL;

    if (!F_ISSET(S2BT(session), WT_BTREE_DISAGGREGATED))
        return (WTI_EVICT_VICTIM_NOT_DISAGG);

    /* A checkpoint cursor's btree is not eligible for the victim cache. */
    if (WT_DHANDLE_IS_CHECKPOINT(S2BT(session)->dhandle))
        return (WTI_EVICT_VICTIM_CHECKPOINT_CURSOR);

    /*
     * The cached image is not encrypted, which the read path rejects for an encrypted btree.
     *
     * FIXME-WT-18832: Decide whether encrypted btrees should be cached, and who encrypts the image.
     */
    if (S2BT(session)->kencryptor != NULL)
        return (WTI_EVICT_VICTIM_ENCRYPTED);

    WT_BM *bm = S2BT(session)->bm;
    if (bm == NULL)
        return (WTI_EVICT_VICTIM_NO_BLOCK_MANAGER);

    WT_BLOCK_DISAGG *block_disagg = (WT_BLOCK_DISAGG *)bm->block;
    if (block_disagg == NULL)
        return (WTI_EVICT_VICTIM_NO_BLOCK_MANAGER);

    WT_PAGE_LOG_HANDLE *plh = block_disagg->plhandle;
    if (plh == NULL || plh->plh_cache_put == NULL || plh->plh_cache_available == NULL)
        return (WTI_EVICT_VICTIM_NO_PAGE_LOG);

    if (!plh->plh_cache_available(plh, &session->iface))
        return (WTI_EVICT_VICTIM_CACHE_UNAVAILABLE);

    WT_PAGE *page = ref->page;

    /* Must be a leaf page with disagg info. */
    if (!F_ISSET(ref, WT_REF_FLAG_LEAF))
        return (WTI_EVICT_VICTIM_NOT_LEAF);

    if (page->disagg_info == NULL)
        return (WTI_EVICT_VICTIM_NO_DISAGG_INFO);

    /*
     * Only cache a page whose in-memory image is consistent with its block metadata: either it was
     * never reconciled since being read, or reconciliation replaced it and retained the new image.
     */
    const WT_PAGE_HEADER *disk_image = __evict_page_disagg_image(page);
    if (disk_image == NULL)
        return (WTI_EVICT_VICTIM_NO_IMAGE);

    /*
     * The cache stores the image under the backing block's identity, so only cache an image that
     * carries the backing block's write generation. Skipping a stale image only delays the put
     * until the page is read back.
     */
    if (disk_image->write_gen != __wt_page_write_gen(page))
        return (WTI_EVICT_VICTIM_NO_IMAGE);

    /*
     * A stored image is never empty. An empty page only comes from a delta merge, which records a
     * non-zero delta count.
     *
     * FIXME-WT-18918: free the old block instead of skip-writing the empty page. Once that lands
     * nothing can produce this image, so turn this check into an assert.
     */
    if (disk_image->u.entries == 0 && page->disagg_info->block_meta.delta_count == 0)
        return (WTI_EVICT_VICTIM_NO_IMAGE);

    if (page->disagg_info->block_meta.page_id == WT_BLOCK_INVALID_PAGE_ID)
        return (WTI_EVICT_VICTIM_INVALID_PAGE_ID);

    /* Cannot cache root pages. */
    if (__wt_ref_is_root(ref))
        return (WTI_EVICT_VICTIM_ROOT);

    /*
     * Pages from cold collections must never enter the victim cache: caching cold data wastes
     * capacity that should serve hot pages. Skipping here also avoids the compression and checksum
     * work below.
     */
    if (S2BT(session)->storage_tier == WT_BTREE_STORAGE_TIER_COLD) {
        WT_STAT_CONN_INCR(session, disagg_victim_cache_cold_not_cached);
        return (WTI_EVICT_VICTIM_COLD_TIER);
    }

    *diskp = disk_image;
    return (WTI_EVICT_VICTIM_OK);
}

/*
 * __evict_page_victim_cache --
 *     Check eligibility and put page in victim cache if applicable.
 */
static void
__evict_page_victim_cache(WT_SESSION_IMPL *session, WT_REF *ref)
{
    const WT_PAGE_HEADER *disk_image;

    WT_ASSERT(session, !F_ISSET_ATOMIC_32(S2BT(session), WT_BTREE_AWAITS_PUBLISH));

    WTI_EVICT_VICTIM_REASON reason = __evict_page_victim_cache_eligible(session, ref, &disk_image);
    if (reason != WTI_EVICT_VICTIM_OK) {
        if (__evict_page_victim_cache_reason_per_page(reason))
            __wt_verbose_debug3(session, WT_VERB_EVICTION, "victim cache: page %p not cached: %s",
              (void *)ref->page, __evict_page_victim_cache_reason_str(reason));
        return;
    }
    WT_ASSERT(session, disk_image != NULL);

    /* Eligibility has already confirmed the disagg page log handle exists. */
    WT_PAGE_LOG_HANDLE *plh = ((WT_BLOCK_DISAGG *)S2BT(session)->bm->block)->plhandle;
    WT_PAGE *page = ref->page;
    WT_PAGE_BLOCK_META *block_meta = &page->disagg_info->block_meta;

    /* Eligibility has already confirmed the image carries the backing block's write generation. */
    WT_ASSERT(session, __wt_page_write_gen(page) == disk_image->write_gen);

    /* Time every attempt: compression and checksum are spent whether or not the put succeeds. */
    uint64_t time_start = __wt_clock(session);

    /*
     * Victim cache: store evicted pages in disagg cache. The format must match what disagg read
     * path expects: WT_PAGE_HEADER + WT_BLOCK_DISAGG_HEADER + data
     */
    WT_ITEM buf_orig = {
      .data = disk_image,
      .size = disk_image->mem_size,
      .mem = (void *)disk_image,
      .memsize = disk_image->mem_size,
      .flags = 0,
    };
    WT_ITEM *cache_buf = NULL;
    WT_DECL_RET;
    WT_PAGE_HEADER *dsk;
    bool compressed = false;
    bool data_checksum = true;

    /*
     * Compress the page before caching it. A non-zero return is a genuine failure - scratch buffer
     * allocation (OOM), the compressor's pre_size, or the compress callback itself. The block being
     * too small or incompressible is reported with a zero return. Such failures should be rare.
     * Compression here is best effort: the victim cache needs it for neither correctness nor
     * effectiveness, so on failure we log the error and cache the uncompressed image rather than
     * abandon the put. We deliberately don't propagate it - this is optional cache population, not
     * an operation worth failing.
     */
    if ((ret = __wt_bm_compress(session, &buf_orig, false, &cache_buf, NULL, &compressed)) != 0) {
        __wt_err(session, ret,
          "victim cache: failed to compress block before caching, caching uncompressed");
        ret = 0;
        WT_UNUSED(ret); /* Quiet clang analyzer. */
    }

    /* We want a copy because eviction owns the page but not the disk image. */
    if (cache_buf == NULL) {
        if ((ret = __wt_scr_alloc(session, buf_orig.size, &cache_buf)) == 0)
            ret = __wt_buf_set(session, cache_buf, buf_orig.data, buf_orig.size);
        if (ret != 0) {
            __wt_err(
              session, ret, "victim cache: failed to copy the page image, skipping insertion");
            __wt_scr_free(session, &cache_buf);
            return;
        }
    }

    /* Point dsk to the cache buffer's page header. */
    dsk = (WT_PAGE_HEADER *)cache_buf->mem;

    /*
     * Determine if full data checksum is needed based on btree config. This follows the same logic
     * as __wt_bm_write_page.
     */
    switch (S2BT(session)->checksum) {
    case CKSUM_ON:
        break;
    case CKSUM_OFF:
        data_checksum = false;
        break;
    case CKSUM_UNCOMPRESSED:
        data_checksum = !compressed;
        break;
    case CKSUM_UNENCRYPTED:
        /* Not encrypted in this path. */
        break;
    }

    /*
     * Fill in the disagg block header following the pattern from __wti_block_disagg_write_internal.
     * The disagg block header is at WT_BLOCK_HEADER_REF (after the page header).
     */
    WT_BLOCK_DISAGG_HEADER *blk = WT_BLOCK_HEADER_REF(cache_buf->data);
    WT_ASSERT(session,
      blk->magic == WT_BLOCK_DISAGG_MAGIC_BASE || blk->magic == WT_BLOCK_DISAGG_MAGIC_DELTA);

    blk->previous_checksum = block_meta->checksum;
    blk->flags = 0;
    if (data_checksum)
        F_SET(blk, WT_BLOCK_DISAGG_DATA_CKSUM);
    if (compressed)
        F_SET(blk, WT_BLOCK_DISAGG_COMPRESSED);
    /* Mark as cached so read path skips address cookie checksum match. */
    F_SET(blk, WT_BLOCK_DISAGG_MODIFIED);
    /* Not encrypted in this path. */

    /*
     * Checksum after the page header is little-endian. The read path verifies the stored image
     * before swapping the header back to native order.
     */
    __wt_page_header_byteswap(dsk);

    /* Calculate checksum following __wti_block_disagg_write_internal. */
    blk->checksum = 0;
    blk->checksum = __wt_checksum(cache_buf->data,
      data_checksum ? cache_buf->size : WT_MIN(cache_buf->size, WT_BLOCK_COMPRESS_SKIP));

    WT_PAGE_LOG_PUT_ARGS args = {
      .backlink_lsn = block_meta->backlink_lsn,
      .base_lsn = block_meta->base_lsn,
      .backlink_checkpoint_id = 0,
      .base_checkpoint_id = 0,
      .delta_count = block_meta->delta_count,
      .image_size = disk_image->mem_size,
      .flags = compressed ? WT_PAGE_LOG_COMPRESSED : 0,
      .lsn = block_meta->disagg_lsn,
    };

    /* Caching here is best effort, don't bubble up the error if it fails. */
    if ((ret = plh->plh_cache_put(
           plh, &session->iface, block_meta->page_id, 0, &args, cache_buf)) != 0)
        __wt_err(session, ret, "victim cache: failed to cache page");
    bool cached = ret == 0;

    __wt_scr_free(session, &cache_buf);

    uint64_t elapsed = WT_CLOCKDIFF_US(__wt_clock(session), time_start);
    WT_STAT_CONN_INCRV(session, disagg_victim_cache_put_time, elapsed);
    if (!F_ISSET(session, WT_SESSION_INTERNAL))
        WT_STAT_CONN_INCRV(session, disagg_victim_cache_app_thread_put_time, elapsed);
    __wt_atomic_stats_max_uint64(&S2C(session)->evict->evict_max_victim_cache_put_us, elapsed);

    if (cached) {
        WT_STAT_CONN_INCR(session, disagg_victim_cache_puts);
        if (!F_ISSET(session, WT_SESSION_INTERNAL))
            WT_STAT_CONN_INCR(session, disagg_victim_cache_app_thread_puts);
    } else
        WT_STAT_CONN_INCR(session, disagg_victim_cache_put_failures);
}

/*
 * __evict_stats_update --
 *     Update the stats of eviction.
 *
 */
static void
__evict_stats_update(WT_SESSION_IMPL *session, WT_EVICT_TIMELINE *timeline, uint8_t flags)
{
    WT_CONNECTION_IMPL *conn;
    uint64_t eviction_time, eviction_time_milliseconds;
    bool ingest = F_ISSET(S2BT(session), WT_BTREE_GARBAGE_COLLECT);
    conn = S2C(session);

    if (timeline->reentry_hs_eviction) {
        timeline->reentry_hs_evict_finish = __wt_clock(session);
        eviction_time =
          WT_CLOCKDIFF_US(timeline->reentry_hs_evict_finish, timeline->reentry_hs_evict_start);
    } else {
        timeline->evict_finish = __wt_clock(session);
        eviction_time = WT_CLOCKDIFF_US(timeline->evict_finish, timeline->evict_start);
    }
    if (LF_ISSET(WT_EVICT_STATS_SUCCESS)) {
        if (LF_ISSET(WT_EVICT_STATS_URGENT)) {
            if (LF_ISSET(WT_EVICT_STATS_FORCE_HS))
                WT_STAT_CONN_INCR(session, eviction_force_hs_success);
            if (LF_ISSET(WT_EVICT_STATS_CLEAN))
                WT_STAT_CONN_INCR(session, eviction_force_clean);
            else
                WT_STAT_CONN_INCR(session, eviction_force_dirty);
            if (ingest)
                WT_STAT_CONN_INCR(session, eviction_force_ingest_success);
        }

        if (LF_ISSET(WT_EVICT_STATS_CLEAN))
            WT_STAT_CONN_DSRC_INCR(session, cache_eviction_clean);
        else
            WT_STAT_CONN_DSRC_INCR(session, cache_eviction_dirty);

        if (ingest)
            WT_STAT_CONN_INCR(session, eviction_ingest_success);

        /* Count page evictions in parallel with checkpoint. */
        if (__wt_atomic_load_bool_v_relaxed(&conn->txn_global.checkpoint_running))
            WT_STAT_CONN_INCR(session, eviction_pages_in_parallel_with_checkpoint);
    } else {
        if (LF_ISSET(WT_EVICT_STATS_URGENT)) {
            if (LF_ISSET(WT_EVICT_STATS_FORCE_HS))
                WT_STAT_CONN_INCR(session, eviction_force_hs_fail);
            WT_STAT_CONN_INCR(session, eviction_force_fail);
            if (ingest)
                WT_STAT_CONN_INCR(session, eviction_force_ingest_fail);
        }

        WT_STAT_CONN_DSRC_INCR(session, eviction_fail);
        if (ingest)
            WT_STAT_CONN_INCR(session, eviction_fail_ingest);
    }
    if (!timeline->reentry_hs_eviction) {
        eviction_time_milliseconds = eviction_time / WT_THOUSAND;
        __wt_atomic_stats_max_uint64(
          &conn->evict->evict_max_ms_per_checkpoint, eviction_time_milliseconds);
        __wt_atomic_stats_max_uint64(&conn->evict->evict_max_ms, eviction_time_milliseconds);

        /*
         * Reconciliation warns about itself when it takes more than a minute. Warn here when the
         * eviction as a whole did, but its reconciliation didn't: the time went to the work around
         * reconciliation, such as the in-memory split or the tree update after it, or was spread
         * across both.
         */
        uint64_t rec_us = WT_CLOCKDIFF_US(
          timeline->reconcile.reconcile_finish, timeline->reconcile.reconcile_start);
        if (eviction_time > WT_MINUTE * WT_MILLION && rec_us <= WT_MINUTE * WT_MILLION)
            __wt_verbose_warning(session, WT_VERB_EVICTION,
              "Eviction took more than 1 minute (%" PRIu64 "us) on %s. Reconciliation took %" PRIu64
              "us, outside reconciliation took %" PRIu64 "us.",
              eviction_time, S2BT(session)->dhandle->name, rec_us, eviction_time - rec_us);
    } else {
        /*
         * We are in the reentrant history store eviction inside a data store reconciliation. Add to
         * the total time taken to do the reentrant history store eviction.
         */
        session->total_reentry_hs_eviction_time +=
          WT_CLOCKDIFF_MS(timeline->reentry_hs_evict_finish, timeline->reentry_hs_evict_start);
    }
}

/* !!!
 * __wt_evict --
 *     Evict a page from memory by taking exclusive access to the page.
 *
 *     Based on the page's state, the function either reconciles and writes the page to disk or
 *     simply discards it from the cache. It is called by both eviction worker threads and
 *     application threads.
 *
 *     Input parameters:
 *       (1) `ref`: Reference to the page getting evicted.
 *       (2) `previous_state`: Previous state of the page's reference, restored if the page cannot
 *           be evicted.
 *       (3) `flags`: Eviction-related flags indicating conditions such as `urgent eviction`,
 *           `no splits`, or `tree closing`.
 *
 *     Return an error code for cases blocking exclusive access to the page, failure in
 *     reconciliation, or certain conditions preventing the page's eviction.
 */
int
__wt_evict(WT_SESSION_IMPL *session, WT_REF *ref, WT_REF_STATE previous_state, uint32_t flags)
{
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_EVICT_TIMELINE timeline;
    WT_PAGE *page;
    uint64_t page_size;
    uint8_t stats_flags;
    bool evict_clean, closing, ebusy_only, inmem_split, is_dirty, tree_dead;

    conn = S2C(session);
    page = ref->page;
    closing = LF_ISSET(WT_EVICT_CALL_CLOSING);
    stats_flags = 0;
    evict_clean = ebusy_only = is_dirty = false;

    __wt_verbose_debug3(
      session, WT_VERB_EVICTION, "page %p (%s)", (void *)page, __wt_page_type_string(page->type));

    tree_dead = F_ISSET(session->dhandle, WT_DHANDLE_DEAD);
    if (tree_dead)
        LF_SET(WT_EVICT_CALL_NO_SPLIT);

    /* Re-entry into eviction is possible; a nested eviction times itself separately. */
    WT_CLEAR(timeline);
    if (__wt_session_gen((session), (WT_GEN_EVICT)) == 0)
        timeline.evict_start = __wt_clock(session);
    else {
        timeline.reentry_hs_eviction = true;
        timeline.reentry_hs_evict_start = __wt_clock(session);
    }

    /*
     * Enter the eviction and split generation. If we re-enter eviction, leave the previous
     * generation (eviction or split) generation (which must be as low as the current generation),
     * untouched.
     */
    WT_ENTER_GENERATION(session, WT_GEN_EVICT);
    WT_ENTER_GENERATION(session, WT_GEN_SPLIT);

    /*
     * Checkpoint waits for evictions only if the tree has one in progress. The full barrier makes
     * sure checkpoint sees this eviction or this eviction sees the sync state. Entering the
     * eviction generation already does this for a first-level eviction.
     */
    if (timeline.reentry_hs_eviction)
        WT_FULL_BARRIER();

    /*
     * Immediately increment the forcible eviction counter, we might do an in-memory split and not
     * an eviction, which skips the other statistics.
     */
    if (LF_ISSET(WT_EVICT_CALL_URGENT)) {
        FLD_SET(stats_flags, WT_EVICT_STATS_URGENT);
        WT_STAT_CONN_INCR(session, eviction_force);

        /*
         * Track history store pages being force evicted while holding a history store cursor open.
         */
        if (session->hs_cursor_counter > 0 && WT_IS_HS(session->dhandle)) {
            FLD_SET(stats_flags, WT_EVICT_STATS_FORCE_HS);
            WT_STAT_CONN_INCR(session, eviction_force_hs);
        }
    }

    /*
     * Get exclusive access to the page if our caller doesn't have the tree locked down.
     */
    if (!closing) {
        WT_ERR(__evict_exclusive(session, ref));

        /*
         * Now the page is locked, remove it from the LRU eviction queue. We have to do this before
         * freeing the page memory or otherwise touching the reference because eviction paths assume
         * a non-NULL reference on the queue is pointing at valid memory.
         */
        __wti_evict_queue_clear_page(session, ref);
    }

    if (F_ISSET_ATOMIC_16(page, WT_PAGE_PREFETCH))
        WT_STAT_CONN_INCR(session, eviction_consider_prefetch);

    /*
     * Review the page for conditions that would block its eviction. If the check fails (for
     * example, we find a page with active children), quit. Make this check for clean pages, too:
     * while unlikely eviction would choose an internal page with children, it's not disallowed.
     */
    WT_ERR(__evict_review(session, ref, flags, &inmem_split));

    /*
     * If we decide to do an in-memory split. Do it now. If an in-memory split completes, the page
     * stays in memory and the tree is left in the desired state: avoid the usual cleanup.
     */
    if (inmem_split) {
        WT_ERR(__wt_split_insert(session, ref));
        goto done;
    }

    /*
     * A page on an outdated disaggregated btree that is not clean-evictable carries content that
     * can never be written to shared storage nor read back from it. While the previous generation's
     * readers still hold the handle, keep such a page resident so a reader positioned elsewhere on
     * the tree can navigate back to it; the stepdown is only elegant if reads survive it. Once the
     * last reader releases the handle, discard the page cleanly rather than routing it to a dirty
     * split that would fail against shared storage. A clean-evictable page is exempt from the gate:
     * its disk image is fully described by the page's address, so it can be re-read from storage
     * and eviction may discard it normally even with readers present.
     */
    if (__wt_btree_is_outdated_disagg(session) && !__wt_page_evict_clean(page)) {
        if (__wt_atomic_load_int32_relaxed(&session->dhandle->session_inuse) > 0) {
            ret = __wt_set_return(session, EBUSY);
            goto err;
        }
        __wt_page_modify_clear(session, page);
    }

    if (__wt_page_is_modified(page))
        is_dirty = true;

    /*
     * Track the largest page size seen at eviction, it tells us something about our ability to
     * force pages out before they're larger than the cache. We don't care about races, it's just a
     * statistic.
     */
    page_size = __wt_atomic_load_size_relaxed(&page->memory_footprint);

    if (!is_dirty)
        /* Clean page */
        __wt_atomic_stats_max_uint64(
          &conn->evict->evict_max_clean_page_size_per_checkpoint, page_size);
    else
        /* Dirty page */
        __wt_atomic_stats_max_uint64(
          &conn->evict->evict_max_dirty_page_size_per_checkpoint, page_size);

    /* Check if the page has updates */
    if (page->modify != NULL)
        __wt_atomic_stats_max_uint64(
          &conn->evict->evict_max_updates_page_size_per_checkpoint, page_size);

    /*
     * No need to reconcile the page if it is from a dead tree or it is clean. Stable tables on the
     * follower are never modified, and should never be reconciled.
     */
    if (!tree_dead && is_dirty) {
        WT_ASSERT(session,
          ref->page->disagg_info == NULL ||
            __wt_atomic_load_bool_relaxed(&conn->layered_table_manager.leader));
        WT_ERR(__evict_reconcile(session, ref, flags, &timeline.reconcile));
    }

    /* After this spot, the only recoverable failure is EBUSY. */
    ebusy_only = true;

    /*
     * Check we are not evicting an accessible internal page with an active split generation. We
     * should be able to evict anything if we are closing the dhandle, when the dhandle is already
     * dead, or when we have exclusive access to the dhandle.
     */
    WT_ASSERT(session,
      closing || !F_ISSET(ref, WT_REF_FLAG_INTERNAL) ||
        F_ISSET(session->dhandle, WT_DHANDLE_DEAD | WT_DHANDLE_EXCLUSIVE) ||
        !__wt_gen_active(session, WT_GEN_SPLIT, page->pg_intl_split_gen));

    /* Count evictions of internal pages during normal operation. */
    if (!closing && F_ISSET(ref, WT_REF_FLAG_INTERNAL))
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_internal);

    /*
     * Figure out whether reconciliation was done on the page. An outdated disaggregated page has
     * had its dirty flag cleared above, but a non-zero reconciliation result left over from the
     * leader era keeps the clean check false and would route the page to a dirty split that can
     * never write back to shared storage. Force clean eviction so the page is discarded instead of
     * trapped in cache.
     */
    if (__wt_page_evict_clean(page) || __wt_btree_is_outdated_disagg(session)) {
        evict_clean = true;
        FLD_SET(stats_flags, WT_EVICT_STATS_CLEAN);
    }

    /* Update the reference and discard the page. */
    if (__wt_ref_is_root(ref))
        __wt_ref_out(session, ref);
    else if ((evict_clean && !__wt_btree_stays_in_memory(S2BT(session))) || tree_dead)
        /*
         * Pages that belong to dead trees never write back to disk and can't support page splits.
         */
        WT_ERR(__evict_page_clean_update(session, ref, flags));
    else
        WT_ERR(__evict_page_dirty_update(session, ref, flags));

    /*
     * We have loaded the new disk image and updated the tree structure. We can no longer fail after
     * this point.
     */

    if (0) {
err:
        /* If the page was discarded, leave the page and its ref alone. */
        WT_ASSERT(session, ref->page != NULL || (ebusy_only && ret != EBUSY));
        if (ref->page != NULL) {
            ++page->evict_page_attempts;
            __wt_atomic_stats_max_uint16(
              &conn->evict->evict_max_evict_page_attempts, page->evict_page_attempts);

            if (!closing)
                __evict_exclusive_clear(session, ref, previous_state);
        }

        if (ebusy_only && ret != EBUSY)
            ret = __wt_panic(session, ret, "eviction failed when only EBUSY is allowed");
    }

done:
    if (ret == 0)
        FLD_SET(stats_flags, WT_EVICT_STATS_SUCCESS);
    __evict_stats_update(session, &timeline, stats_flags);

    /* Leave any local eviction generation. */
    WT_LEAVE_GENERATION(session, WT_GEN_SPLIT);
    WT_LEAVE_GENERATION(session, WT_GEN_EVICT);

    return (ret);
}

/*
 * __evict_delete_ref --
 *     Mark a page reference deleted and check if the parent can reverse split.
 */
static int
__evict_delete_ref(WT_SESSION_IMPL *session, WT_REF *ref, uint32_t flags)
{
    WT_DECL_RET;
    WT_PAGE *parent;
    WT_PAGE_INDEX *pindex;
    uint32_t ndeleted;

    if (__wt_ref_is_root(ref))
        return (0);

    /*
     * Avoid doing reverse splits when closing the file, it is wasted work and some structures may
     * have already been freed.
     */
    if (!LF_ISSET(WT_EVICT_CALL_NO_SPLIT | WT_EVICT_CALL_CLOSING)) {
        parent = (WT_PAGE *)__wt_atomic_load_ptr_relaxed(&ref->home);
        WT_INTL_INDEX_GET(session, parent, pindex);
        ndeleted = __wt_atomic_add_uint32_v(&pindex->deleted_entries, 1);

        /*
         * If more than 10% of the parent references are deleted, try a reverse split. Don't bother
         * if there is a single deleted reference: the internal page is empty and we have to wait
         * for eviction to notice.
         *
         * This will consume the deleted ref (and eventually free it). If the reverse split can't
         * get the access it needs because something is busy, be sure that the page still ends up
         * marked deleted.
         *
         * Don't do it if we are a VLCS tree and the child we're deleting is the leftmost child. The
         * reverse split will automatically remove the page entirely, creating a namespace gap at
         * the beginning of the internal page, and that leaves search nowhere to go. Note that the
         * situation will be handled safely if another child gets deleted, or if eviction comes for
         * a visit.
         */
        if (ndeleted > pindex->entries / 10 && pindex->entries > 1) {
            if (S2BT(session)->type == BTREE_COL_VAR && ref == pindex->index[0])
                WT_STAT_CONN_DSRC_INCR(session, cache_reverse_splits_skipped_vlcs);
            else {
                if ((ret = __wt_split_reverse(session, ref)) == 0) {
                    WT_STAT_CONN_DSRC_INCR(session, cache_reverse_splits);
                    return (0);
                }
                WT_RET_BUSY_OK(ret);

                /*
                 * The child must be locked after a failed reverse split.
                 */
                WT_ASSERT(session, WT_REF_GET_STATE(ref) == WT_REF_LOCKED);
            }
        }
    }

    WT_REF_SET_STATE(ref, WT_REF_DELETED);
    return (0);
}

/*
 * __evict_page_clean_update --
 *     Update a clean page's reference on eviction.
 */
static int
__evict_page_clean_update(WT_SESSION_IMPL *session, WT_REF *ref, uint32_t flags)
{
    WT_DECL_RET;
    bool closing, instantiated, tree_dead;

    closing = FLD_ISSET(flags, WT_EVICT_CALL_CLOSING);
    tree_dead = F_ISSET(session->dhandle, WT_DHANDLE_DEAD);

    /*
     * We might discard an instantiated deleted page, because instantiated pages are not marked
     * dirty by default. Check this before discarding the modify structure in __wt_ref_out.
     */
    if (ref->page->modify != NULL && ref->page->modify->instantiated)
        instantiated = true;
    else {
        WT_ASSERT(session, ref->page_del == NULL);
        instantiated = false;
    }

    if (!instantiated && !tree_dead && !F_ISSET(S2C(session), WT_CONN_IN_MEMORY) &&
      !F_ISSET(S2BT(session), WT_BTREE_IN_MEMORY) && !closing)
        __evict_page_victim_cache(session, ref);

    /*
     * Discard the page and update the reference structure. A leaf page without a disk address is a
     * deleted page that either was created empty and never written out, or had its on-disk page
     * discarded already after the deletion became globally visible. It is not immediately clear if
     * it's possible to get an internal page without a disk address here, but if one appears it can
     * be deleted. (Note that deleting an internal page implicitly turns it into a leaf.)
     *
     * A page with a disk address is now on disk, unless it was deleted and instantiated and then
     * evicted unmodified, in which case it is still deleted. In the latter case set the state back
     * to WT_REF_DELETED.
     */
    __wt_ref_out(session, ref);
    if (ref->addr == NULL) {
        WT_WITH_PAGE_INDEX(session, ret = __evict_delete_ref(session, ref, flags));
        WT_RET_BUSY_OK(ret);
    } else
        WT_REF_SET_STATE(ref, instantiated ? WT_REF_DELETED : WT_REF_DISK);

    return (0);
}

/*
 * __evict_page_dirty_update --
 *     Update a dirty page's reference on eviction.
 */
static int
__evict_page_dirty_update(WT_SESSION_IMPL *session, WT_REF *ref, uint32_t evict_flags)
{
    WT_ADDR *addr;
    WT_DECL_RET;
    WT_MULTI multi;
    WT_PAGE_MODIFY *mod;
    bool closing;
    void *tmp;

    mod = ref->page->modify;
    closing = FLD_ISSET(evict_flags, WT_EVICT_CALL_CLOSING);

    WT_ASSERT(session, ref->addr == NULL || F_ISSET(S2BT(session), WT_BTREE_DISAGGREGATED));

    switch (mod->rec_result) {
    case WT_PM_REC_EMPTY:
        /*
         * Page is empty: Update the parent to reference a deleted page. Reconciliation left the
         * page "empty", so there's no older transaction in the system that might need to see an
         * earlier version of the page. There's no backing address, if we're forced to "read" into
         * that namespace, we instantiate a new page instead of trying to read from the backing
         * store.
         */
        __wt_ref_out(session, ref);
        WT_WITH_PAGE_INDEX(session, ret = __evict_delete_ref(session, ref, evict_flags));
        WT_RET_BUSY_OK(ret);
        break;
    case WT_PM_REC_MULTIBLOCK:
        /*
         * Multiple blocks: Either a split where we reconciled a page and it turned into a lot of
         * pages or an in-memory page that got too large, we forcibly evicted it, and there wasn't
         * anything to write.
         *
         * The latter is a special case of forced eviction. Imagine a thread updating a small set
         * keys on a leaf page. The page is too large or has too many deleted items, so we try and
         * evict it, but after reconciliation there's only a small amount of live data (so it's a
         * single page we can't split), and if there's an older reader somewhere, there's data on
         * the page we can't write (so the page can't be evicted). In that case, we end up here with
         * a single block that we can't write. Take advantage of the fact we have exclusive access
         * to the page and rewrite it in memory.
         */
        if (mod->mod_multi_entries == 1) {
            WT_ASSERT(session, !closing);
            /* A disaggregated page must have a retained image to re-instantiate from. */
            WT_ASSERT(
              session, ref->page->disagg_info == NULL || mod->mod_multi[0].disk_image != NULL);
            WT_RET(__wt_split_rewrite(session, ref, &mod->mod_multi[0]));
        } else
            WT_RET(__wt_split_multi(session, ref, closing));
        break;
    case WT_PM_REC_REPLACE:
        /*
         * Eviction wants to keep this page if we have a disk image, re-instantiate the page in
         * memory, else discard the page. On close, re-instantiation is pointless: discard the
         * retained image and take the clean eviction path.
         */
        if (closing)
            __wt_page_image_discard(session, mod);
        if (mod->mod_disk_image == NULL) {
            /*
             * 1-for-1 page swap: Update the parent to reference the replacement page.
             *
             * It's possible to see an empty disk address if the previous reconciliation skipped
             * writing the page.
             */
            if (mod->mod_replace.block_cookie != NULL) {
                WT_ASSERT(session, ref->addr == NULL);
                WT_RET(__wt_calloc_one(session, &addr));
                *addr = mod->mod_replace;
                mod->mod_replace.block_cookie = NULL;
                mod->mod_replace.block_cookie_size = 0;
                ref->addr = addr;
            } else
                WT_ASSERT(
                  session, F_ISSET(S2BT(session), WT_BTREE_DISAGGREGATED) && ref->addr != NULL);
            /*
             * A disaggregated page discarded without a disk image must have its backing block
             * behind the materialization frontier so it can be read back safely.
             */
            WT_ASSERT(session,
              ref->page->disagg_info == NULL || closing ||
                __wt_materialization_check(session, ref->page->disagg_info->rec_lsn_max));
            /*
             * An instantiated deleted page either writes a replacement image, clearing the
             * instantiated flag, or is restored in memory and cannot reach this path.
             */
            WT_ASSERT(session, !ref->page->modify->instantiated);
            __wt_page_modify_clear(session, ref->page);
            __wt_ref_out(session, ref);
            WT_REF_SET_STATE(ref, WT_REF_DISK);
        } else {
            /* The split code works with WT_MULTI structures, build one for the disk image. */
            memset(&multi, 0, sizeof(multi));
            multi.disk_image = mod->mod_disk_image;
            multi.addr = mod->mod_replace;
            if (ref->page->disagg_info != NULL) {
                WT_RET(__wt_calloc_one(session, &multi.block_meta));
                *multi.block_meta = ref->page->disagg_info->block_meta;
            }
            /*
             * Store the disk image to a temporary pointer in case we fail to rewrite the page and
             * we need to link the new disk image back to the old disk image.
             */
            tmp = mod->mod_disk_image;
            mod->mod_disk_image = NULL;
            ret = __wt_split_rewrite(session, ref, &multi);
            __wt_free(session, multi.block_meta);
            if (ret != 0) {
                mod->mod_disk_image = tmp;
                return (ret);
            }
            /*
             * The new page owns the image now. Discarding the old page releases the accounting for
             * it, so we don't need to decr image byte count here.
             */
            WT_STAT_CONN_DSRC_INCR(session, cache_scrub_restore);
        }

        break;
    default:
        return (__wt_illegal_value(session, mod->rec_result));
    }

    return (0);
}

/*
 * __evict_child_check --
 *     Review an internal page for active children.
 */
static int
__evict_child_check(WT_SESSION_IMPL *session, WT_REF *parent)
{
    WT_REF *child;
    bool busy, visible;

    busy = false;

    /*
     * There may be cursors in the tree walking the list of child pages. The parent is locked, so
     * all we care about is cursors already in the child pages, no thread can enter them. Any cursor
     * moving through the child pages must be hazard pointer coupling between pages, where the page
     * on which it currently has a hazard pointer must be in a state other than on-disk. Walk the
     * child list forward, then backward, to ensure we don't race with a cursor walking in the
     * opposite direction from our check.
     */
    WT_INTL_FOREACH_BEGIN (session, parent->page, child) {
        /* It isn't safe to evict if there is a child on the pre-fetch queue. */
        if (F_ISSET_ATOMIC_8(child, WT_REF_FLAG_PREFETCH)) {
            busy = true;
            break;
        }

        switch (WT_REF_GET_STATE(child)) {
        case WT_REF_DISK:    /* On-disk */
        case WT_REF_DELETED: /* On-disk, deleted */
            break;
        case WT_REF_MEM:
            /*
             * Internal pages are only marked to be evicted soon once all of their children are
             * gone. A child is back in memory, so that no longer holds: return the page to a normal
             * read generation, otherwise every release of the page retries a forced eviction that
             * fails here for as long as the child stays in memory.
             */
            if (__wt_evict_page_is_soon(parent->page))
                __wti_evict_read_gen_new(session, parent->page);
            busy = true;
            break;
        default:
            busy = true;
        }
        if (busy)
            break;
    }
    WT_INTL_FOREACH_END;

    if (busy)
        return (__wt_set_return(session, EBUSY));

    WT_INTL_FOREACH_REVERSE_BEGIN (session, parent->page, child) {
        switch (WT_REF_GET_STATE(child)) {
        case WT_REF_DISK:    /* On-disk */
        case WT_REF_DELETED: /* On-disk, deleted */
            break;
        default:
            return (__wt_set_return(session, EBUSY));
        }
    }
    WT_INTL_FOREACH_END;

    /*
     * It is always OK to evict pages from checkpoint cursor trees if they don't have children, and
     * visibility checks for pages found to be deleted in the checkpoint aren't needed (or correct
     * when done in eviction threads).
     */
    if (WT_READING_CHECKPOINT(session))
        return (0);

    /*
     * The fast check is done and there are no cursors in the child pages. Make sure the child
     * WT_REF structures pages can be discarded.
     */
    WT_INTL_FOREACH_BEGIN (session, parent->page, child) {

        switch (WT_REF_GET_STATE(child)) {
        case WT_REF_DISK: /* On-disk */
            break;
        case WT_REF_DELETED: /* On-disk, deleted */
                             /*
                              * If the child page was part of a truncate, transaction rollback might
                              * switch this page into its previous state at any time, so the delete
                              * must be resolved before the parent can be evicted.
                              *
                              * We have the internal page locked, which prevents a search from
                              * descending into it. However, a walk from an adjacent leaf page could
                              * attempt to hazard couple into a child page and free the page_del
                              * structure as we are examining it. Flip the state to locked to make
                              * this check safe: if that fails, we have raced with a read and should
                              * give up on evicting the parent.
                              */
            if (!WT_REF_CAS_STATE(session, child, WT_REF_DELETED, WT_REF_LOCKED))
                return (__wt_set_return(session, EBUSY));
            /*
             * Insert a read/acquire barrier so we're guaranteed the page_del state we read below
             * comes after the locking operation on the ref state and therefore after the previous
             * unlock of the ref. Otherwise we might read an inconsistent view of the page deletion
             * info, and while many combinations are harmless and would just lead us to falsely
             * refuse to evict, some (e.g. reading committed as true and a stale durable timestamp
             * from before it was set by commit) are not.
             *
             * Note that while ordinarily a lock acquire should have an acquire (read/any) barrier
             * after it, because we are only reading the write part is irrelevant and a read/read
             * barrier is sufficient.
             *
             * FIXME-WT-9780: this and the CAS should be rolled into a WT_REF_TRYLOCK macro.
             */
            WT_ACQUIRE_BARRIER();

            /*
             * We can evict any truncation that's committed. However, restrictions in reconciliation
             * mean that it needs to be visible to us when we get there. And unfortunately we are
             * upstream of the point where eviction threads get snapshots. Plus, application threads
             * doing eviction can see their own uncommitted truncations. So, use the following
             * logic:
             *     1. First check if the operation is committed. If not, it's not visible for these
             *        purposes.
             *     2. If we already have a snapshot, use it to check visibility.
             *     3. If we do not but we're an eviction thread, go ahead. We will get a snapshot
             *        shortly and any committed operation will be visible in it.
             *     4. Otherwise, check if the operation is globally visible.
             *
             * Even though we specifically can't evict prepared truncations, we don't need to deploy
             * the special-case logic for prepared transactions; prepared
             * transactions aren't committed so they'll fail the first check.
             */
            if (!__wt_page_del_committed_set(child->page_del))
                visible = false;
            else if (F_ISSET(session->txn, WT_TXN_HAS_SNAPSHOT))
                visible = __wt_page_del_visible(session, child->page_del, false);
            else if (F_ISSET(session, WT_SESSION_EVICTION))
                visible = true;
            else
                visible = __wt_page_del_visible_all(session, child->page_del, false);
            WT_REF_SET_STATE(child, WT_REF_DELETED);
            if (!visible)
                return (__wt_set_return(session, EBUSY));
            break;
        default:
            return (__wt_set_return(session, EBUSY));
        }
    }
    WT_INTL_FOREACH_END;

    return (0);
}

/*
 * __evict_review_obsolete_time_window --
 *     Check whether the ref has obsolete time window information and mark it for dirty eviction to
 *     remove those obsolete data. An exclusive lock on the page has already been obtained by the
 *     caller.
 */
static int
__evict_review_obsolete_time_window(WT_SESSION_IMPL *session, WT_REF *ref)
{
    WT_ADDR_COPY addr;
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    WT_MULTI *multi;
    WT_PAGE_MODIFY *mod;
    WT_TIME_AGGREGATE newest_ta;
    uint32_t i;
    char time_string[WT_TIME_STRING_SIZE];

    btree = S2BT(session);
    conn = S2C(session);

    /* Too many pages have been cleaned for this btree. */
    if (__wt_atomic_load_uint32_relaxed(&btree->eviction_obsolete_tw_pages) >=
      conn->heuristic_controls.eviction_obsolete_tw_pages_dirty_max)
        return (0);

    /*
     * Pages that the application threads are evicting should not be included. Reconciliation must
     * be performed when converting a clean page to a dirty page, which can increase latency. This
     * check is bypassed if the session is configured with a debug option to evict the page when it
     * is released and no longer needed.
     */
    if (!F_ISSET(session, WT_SESSION_EVICTION) && !F_ISSET(session, WT_SESSION_DEBUG_RELEASE_EVICT))
        return (0);

    /* Do not perform any obsolete time window cleanup during the startup or shutdown phase. */
    if (F_ISSET(conn, WT_CONN_RECOVERING) || F_ISSET_ATOMIC_32(conn, WT_CONN_CLOSING_CHECKPOINT))
        return (0);

    /* If the file is being checkpointed, other threads can't evict dirty pages. */
    if (__wt_btree_syncing_by_other_sessions(session))
        return (0);

    /* The checkpoint cursor dhandle is read-only and outdated pages are discarded. Do not dirty. */
    if (F_ISSET_ATOMIC_32(btree, WT_BTREE_READONLY) || __wt_btree_is_outdated_disagg(session))
        return (0);

    /*
     * Rewriting internal pages doesn't clean the obsolete time window until the leaf pages are
     * cleared from the obsolete time window.
     */
    WT_ASSERT(session, ref->page != NULL);
    if (WT_PAGE_IS_INTERNAL(ref->page))
        return (0);

    /*
     * Dirtying a disaggregated leaf just to strip its obsolete time window doesn't add any new
     * update, so reconciliation finds nothing newer than what's already durable and skips writing
     * the page, leaving the obsolete time window on disk regardless. Leave that content in place;
     * page-level cleanup still reclaims whole pages.
     */
    if (F_ISSET(btree, WT_BTREE_DISAGGREGATED))
        return (0);

    /* We are only interested in clean pages. */
    if (__wt_page_is_modified(ref->page))
        return (0);

    /* Limit the number of btrees that can be cleaned up. */
    if (__wt_atomic_load_uint32_relaxed(&btree->eviction_obsolete_tw_pages) == 0 &&
      __wt_atomic_load_uint32_relaxed(&btree->checkpoint_cleanup_obsolete_tw_pages) == 0 &&
      __wt_atomic_load_uint32_relaxed(&conn->heuristic_controls.obsolete_tw_btree_count) >=
        conn->heuristic_controls.obsolete_tw_btree_max)
        return (0);

    /* Don't add more cache pressure. */
    if (__wt_evict_needed(session, false, false, false, NULL) || __wt_evict_cache_stuck(session))
        return (0);

    /*
     * Initialize the time aggregate via the merge initialization, so that stop visibility is copied
     * across correctly. That is why we need the stop timestamp/transaction IDs to start as none,
     * otherwise we'd never mark anything as obsolete.
     */
    WT_TIME_AGGREGATE_INIT_MERGE(&newest_ta);

    mod = ref->page->modify;
    if (mod != NULL && mod->rec_result == WT_PM_REC_MULTIBLOCK) {
        /* Calculate the max stop time point by traversing all multi addresses. */
        for (multi = mod->mod_multi, i = 0; i < mod->mod_multi_entries; ++multi, ++i)
            WT_TIME_AGGREGATE_MERGE(session, &newest_ta, &multi->addr.ta);
    } else if (mod != NULL && mod->rec_result == WT_PM_REC_REPLACE)
        WT_TIME_AGGREGATE_COPY(&newest_ta, &mod->mod_replace.ta);
    else if (__wt_ref_addr_copy(session, ref, &addr))
        WT_TIME_AGGREGATE_COPY(&newest_ta, &addr.ta);

    /* The pages that are removed are eliminated during the checkpoint cleanup procedure. */
    if (WT_TIME_AGGREGATE_HAS_STOP(&newest_ta))
        return (0);

    /*
     * Mark the page as dirty to allow the page reconciliation to remove all information related to
     * an obsolete time window.
     */
    if (__wt_txn_has_newest_and_visible_all(session, newest_ta.newest_txn,
          WT_MAX(newest_ta.newest_start_durable_ts, newest_ta.newest_stop_durable_ts))) {
        __wt_verbose_debug2(session, WT_VERB_EVICTION,
          "%p in-memory page obsolete time window: time aggregate %s", (void *)ref,
          __wt_time_aggregate_to_string(&newest_ta, time_string));

        WT_RET(__wt_page_modify_init(session, ref->page));
        __wt_page_modify_set(session, ref->page);

        /*
         * Save that another tree has been processed if that's the first time it gets cleaned and
         * update the number of pages made dirty for that tree.
         */
        if (__wt_atomic_load_uint32_relaxed(&btree->eviction_obsolete_tw_pages) == 0 &&
          __wt_atomic_load_uint32_relaxed(&btree->checkpoint_cleanup_obsolete_tw_pages) == 0)
            __wt_atomic_add_uint32_relaxed(&conn->heuristic_controls.obsolete_tw_btree_count, 1);
        __wt_atomic_add_uint32_relaxed(&btree->eviction_obsolete_tw_pages, 1);
        WT_STAT_CONN_DSRC_INCR(session, cache_eviction_dirty_obsolete_tw);
    }

    return (0);
}

/*
 * __evict_review --
 *     Review the page and its subtree for conditions that would block its eviction.
 */
static int
__evict_review(WT_SESSION_IMPL *session, WT_REF *ref, uint32_t evict_flags, bool *inmem_splitp)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_PAGE *page;
    bool closing, modified;

    *inmem_splitp = false;

    btree = S2BT(session);
    conn = S2C(session);
    page = ref->page;
    closing = FLD_ISSET(evict_flags, WT_EVICT_CALL_CLOSING);

    /*
     * Fail if an internal has active children, the children must be evicted first. The test is
     * necessary but shouldn't fire much: the eviction code is biased for leaf pages, an internal
     * page shouldn't be selected for eviction until all children have been evicted.
     */
    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL)) {
        WT_WITH_PAGE_INDEX(session, ret = __evict_child_check(session, ref));
        if (ret != 0)
            WT_STAT_CONN_INCR(session, eviction_fail_active_children_on_an_internal_page);
        WT_RET(ret);
    }

    /* It is always OK to evict pages from dead trees if they don't have children. */
    if (F_ISSET(session->dhandle, WT_DHANDLE_DEAD))
        return (0);

    /* Review the obsolete time window information before eviction. */
    WT_RET(__evict_review_obsolete_time_window(session, ref));

    /*
     * Retrieve the modified state of the page. This must happen after the check for evictable
     * internal pages otherwise there is a race where a page could be marked modified due to a child
     * being transitioned to WT_REF_DISK after the modified check and before we visited the ref
     * while walking the parent index.
     */
    modified = __wt_page_is_modified(page);

    /*
     * Clean pages can't be evicted from in memory btrees. This should be uncommon - we don't add
     * clean pages to the queue.
     */
    if (__wt_btree_stays_in_memory(btree) && !modified && !closing)
        return (__wt_set_return(session, EBUSY));

    /* Check if the page can be evicted. */
    if (!closing) {
        /*
         * Update the oldest ID to avoid wasted effort should it have fallen behind current.
         */
        if (modified)
            WT_RET(__wt_txn_update_oldest(session, WT_TXN_OLDEST_STRICT));

        if (!__wt_page_can_evict(session, ref, inmem_splitp))
            return (__wt_set_return(session, EBUSY));

        /* Check for an append-only workload needing an in-memory split. */
        if (*inmem_splitp)
            return (0);
    }

    /* If the page is clean, we're done and we can evict. */
    if (!modified)
        return (0);

    /*
     * If we are trying to evict a dirty page that does not belong to history store(HS) and
     * checkpoint is processing the HS file, avoid evicting the dirty non-HS page for now if the
     * cache is already dominated by dirty HS content.
     *
     * Evicting an non-HS dirty page can generate even more HS content. As we cannot evict HS pages
     * while checkpoint is operating on the HS file, we can end up in a situation where we exceed
     * the cache size limit.
     */
    if (__wt_tsan_suppress_load_bool_v(&conn->txn_global.checkpoint_running_hs) &&
      !WT_IS_HS(btree->dhandle) && __wti_evict_hs_dirty(session) && __wt_cache_full(session)) {
        WT_STAT_CONN_INCR(session, cache_eviction_blocked_checkpoint_hs);
        return (__wt_set_return(session, EBUSY));
    }

    if (!F_ISSET(session, WT_SESSION_DEBUG_RELEASE_EVICT) && F_ISSET(ref, WT_REF_FLAG_LEAF)) {
        if (F_ISSET(btree, WT_BTREE_GARBAGE_COLLECT)) {
            /*
             * If garbage collection is enabled and this page was already reconciled at the current
             * prune timestamp, do not attempt reconciliation again. Repeating the reconciliation
             * without the prune timestamp advancing will yield no progress in garbage collection.
             */
            if (__wti_evict_prune_ts_unmoved(session, page)) {
                WT_STAT_CONN_INCR(session, cache_eviction_blocked_prune_timestamp);
                return (__wt_set_return(session, EBUSY));
            }
        } else if (F_ISSET(conn, WT_CONN_PRECISE_CHECKPOINT)) {
            /*
             * If precise checkpoints are enabled, and this page was already reconciled at a time
             * that services the checkpoint, don't try again. Reconciling the page again without the
             * timestamp moving would result in the same page being written out as last time.
             */
            if (__wti_evict_ckpt_ts_unmoved(session, page)) {
                WT_STAT_CONN_INCR(session, cache_eviction_blocked_precise_checkpoint);
                return (__wt_set_return(session, EBUSY));
            }
        }
    }

    /*
     * If reconciliation is disabled for this thread (e.g., during an eviction that writes to the
     * history store or reading a checkpoint), give up.
     */
    if (F_ISSET(session, WT_SESSION_NO_RECONCILE))
        return (__wt_set_return(session, EBUSY));

    return (0);
}

/*
 * What eviction owes the transaction once reconciliation is done. Every value but NONE reconciles
 * under read-committed isolation.
 */
typedef enum {
    WT_EVICT_SNAP_NONE,    /* No snapshot was set up: reconcile with the caller's visibility. */
    WT_EVICT_SNAP_APP,     /* The application thread's own snapshot: nothing to undo. */
    WT_EVICT_SNAP_RELEASE, /* A snapshot eviction acquired or copied: release it. */
    WT_EVICT_SNAP_RESTORE  /* A snapshot displacing the application's: restore the original. */
} WT_EVICT_SNAPSHOT_STATE;

/*
 * __evict_ckpt_snapshot_required --
 *     Return true if precise checkpoint requires eviction of this tree to be bounded by the running
 *     checkpoint's visibility.
 */
static WT_INLINE bool
__evict_ckpt_snapshot_required(WT_SESSION_IMPL *session)
{
    WT_ASSERT(session, !F_ISSET_ATOMIC_32(S2BT(session), WT_BTREE_AWAITS_PUBLISH));

    return (F_ISSET(S2C(session), WT_CONN_PRECISE_CHECKPOINT) &&
      !F_ISSET(S2BT(session), WT_BTREE_IN_MEMORY));
}

/*
 * __evict_ckpt_snapshot_usable --
 *     Return true if the published checkpoint snapshot is a visibility bound for this tree. The
 *     metadata trees are not covered by it.
 */
static WT_INLINE bool
__evict_ckpt_snapshot_usable(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;

    btree = S2BT(session);

    return (__evict_ckpt_snapshot_required(session) && !WT_IS_ANY_METADATA(btree->dhandle));
}

/*
 * __evict_ckpt_snapshot_bound --
 *     Return true if the published checkpoint snapshot bounds what this tree may write. It does so
 *     until the checkpoint has visited the tree, and for disaggregated storage until the checkpoint
 *     completes: nothing newer than the checkpoint may be evicted before then.
 */
static WT_INLINE bool
__evict_ckpt_snapshot_bound(WT_SESSION_IMPL *session)
{
    WT_BTREE *btree;

    btree = S2BT(session);

    return (__wt_atomic_load_uint64_acquire(&btree->checkpoint_gen) <
        __wt_gen(session, WT_GEN_CHECKPOINT) ||
      (F_ISSET(btree, WT_BTREE_DISAGGREGATED) &&
        __wt_atomic_load_bool_v_relaxed(&S2C(session)->txn_global.checkpoint_running)));
}

/*
 * __evict_ckpt_snapshot_copy --
 *     Copy the running checkpoint's published snapshot into the session's transaction snapshot so
 *     that reconciliation can use it for precise checkpoint eviction visibility. Returns false if
 *     the running checkpoint has not published a snapshot.
 */
static bool
__evict_ckpt_snapshot_copy(WT_SESSION_IMPL *session)
{
    WT_CKPT_EVICTION_SNAP *buf;
    WT_TXN_SNAPSHOT *snap;
    bool copied;

    copied = false;

    /*
     * Hold the generation across the reads below. The publisher writes the inactive buffer and
     * drains this generation after swapping, so holding it stops the buffer named here from being
     * recycled while we read it.
     */
    WT_ENTER_GENERATION(session, WT_GEN_HAS_CKPT_SNAPSHOT);
    /* Take the buffer only when the checkpoint that published it is the one still running. */
    if ((buf = __wt_ckpt_eviction_snap_current(session)) != NULL) {
        snap = &buf->snap;
        session->txn->snapshot_data.snap_min = snap->snap_min;
        session->txn->snapshot_data.snap_max = snap->snap_max;
        session->txn->snapshot_data.snapshot_count = snap->snapshot_count;
        if (snap->snapshot_count > 0)
            memcpy(session->txn->snapshot_data.snapshot, snap->snapshot,
              snap->snapshot_count * sizeof(snap->snapshot[0]));
        /* Stamp the page with the checkpoint that published the snapshot it is reconciled under. */
        session->txn->ckpt_snap_gen = __wt_atomic_load_uint64_relaxed(&buf->gen);
        F_SET(session->txn, WT_TXN_HAS_SNAPSHOT);
        copied = true;
    } else
        WT_STAT_CONN_INCR(session, eviction_ckpt_snapshot_declined);
    WT_LEAVE_GENERATION(session, WT_GEN_HAS_CKPT_SNAPSHOT);

    return (copied);
}

/*
 * __evict_snapshot_teardown --
 *     Undo the snapshot setup eviction did for reconciliation.
 */
static void
__evict_snapshot_teardown(WT_SESSION_IMPL *session, WT_EVICT_SNAPSHOT_STATE snap_state)
{
    /* Restoring the saved snapshot overwrites the one eviction read under. */
    if (snap_state == WT_EVICT_SNAP_RESTORE)
        __wt_txn_snapshot_release_and_restore(session);
    else if (snap_state == WT_EVICT_SNAP_RELEASE)
        __wt_txn_release_snapshot(session);

    /* Reconciliation has taken its copy of the stamp, clear it. */
    session->txn->ckpt_snap_gen = WT_CKPT_SNAP_GEN_NONE;
}

/*
 * __evict_snapshot_evict_thread --
 *     Set up the snapshot an eviction thread reconciles under.
 */
static WT_EVICT_SNAPSHOT_STATE
__evict_snapshot_evict_thread(WT_SESSION_IMPL *session, uint32_t *flagsp)
{
    /*
     * Precise checkpoint bounds what may be written for a tree the checkpoint hasn't finished with:
     * read under the checkpoint's snapshot, or under no snapshot at all if it has not published one
     * we can use.
     */
    if (__evict_ckpt_snapshot_required(session) && __evict_ckpt_snapshot_bound(session)) {
        if (__evict_ckpt_snapshot_usable(session) && __evict_ckpt_snapshot_copy(session))
            return (WT_EVICT_SNAP_RELEASE);

        FLD_SET(*flagsp, WT_REC_VISIBLE_NO_SNAPSHOT);
        return (WT_EVICT_SNAP_NONE);
    }

    /*
     * Eviction threads do not need to pin anything in the cache. We have an exclusive lock for the
     * page being evicted so we are sure that the page will always be there while it is being
     * processed. Therefore, we use snapshot API that doesn't publish shared IDs to the outside
     * world.
     */
    __wt_txn_bump_snapshot(session);
    return (WT_EVICT_SNAP_RELEASE);
}

/*
 * __evict_snapshot_app --
 *     Set up the application thread's own snapshot for reconciliation to read under.
 */
static int
__evict_snapshot_app(
  WT_SESSION_IMPL *session, uint32_t *flagsp, WT_EVICT_SNAPSHOT_STATE *snap_statep)
{
    /*
     * If we couldn't make progress with the existing snapshot, save it and refresh to acquire a new
     * one, restoring the original once eviction is done.
     */
    if (F_ISSET(session->txn, WT_TXN_REFRESH_SNAPSHOT)) {
        WT_RET(__wt_txn_snapshot_save_and_refresh(session));
        WT_STAT_CONN_INCR(session, application_evict_snapshot_refreshed);
        *snap_statep = WT_EVICT_SNAP_RESTORE;
    } else
        *snap_statep = WT_EVICT_SNAP_APP;

    FLD_SET(*flagsp, WT_REC_APP_EVICTION_SNAPSHOT);

    return (0);
}

/*
 * __evict_snapshot_app_ckpt --
 *     Set up the published checkpoint snapshot for an application thread's reconciliation to read
 *     under, so that checkpoint can skip re-reconciling the page later.
 */
static int
__evict_snapshot_app_ckpt(
  WT_SESSION_IMPL *session, uint32_t *flagsp, WT_EVICT_SNAPSHOT_STATE *snap_statep)
{
    bool displaced;

    *snap_statep = WT_EVICT_SNAP_NONE;

    if (!__evict_ckpt_snapshot_bound(session)) {
        FLD_SET(*flagsp, WT_REC_VISIBLE_NO_SNAPSHOT);
        return (0);
    }

    /* Preserve the application's own snapshot while we use the checkpoint's. */
    displaced = F_ISSET(session->txn, WT_TXN_HAS_SNAPSHOT);
    if (displaced)
        WT_RET(__wt_txn_snapshot_save(session));

    if (!__evict_ckpt_snapshot_copy(session)) {
        /*
         * Saving swapped in an empty snapshot buffer while leaving the count behind, so put the
         * application's own snapshot back rather than leaving that mismatch in place.
         */
        if (displaced)
            __wt_txn_snapshot_release_and_restore(session);
        FLD_SET(*flagsp, WT_REC_VISIBLE_NO_SNAPSHOT);
        return (0);
    }

    WT_STAT_CONN_INCR(session, application_evict_checkpoint_snapshot);
    FLD_SET(*flagsp, WT_REC_APP_EVICTION_CKPT_SNAPSHOT);
    *snap_statep = displaced ? WT_EVICT_SNAP_RESTORE : WT_EVICT_SNAP_RELEASE;

    return (0);
}

/*
 * __evict_snapshot_setup --
 *     Set up the visibility snapshot reconciliation will use for this eviction, telling the caller
 *     what teardown owes the transaction afterwards.
 */
static int
__evict_snapshot_setup(
  WT_SESSION_IMPL *session, uint32_t *flagsp, WT_EVICT_SNAPSHOT_STATE *snap_statep)
{
    bool app_thread;

    *snap_statep = WT_EVICT_SNAP_NONE;
    session->txn->ckpt_snap_gen = WT_CKPT_SNAP_GEN_NONE;

    /*
     * Only an application thread evicting its own data brings a snapshot worth reading under. A
     * checkpoint writes only the metadata trees, and it hides its transaction ID from the global
     * table, so a snapshot shows its uncommitted updates there as committed. Do not read under a
     * snapshot when evicting those trees.
     */
    app_thread = !F_ISSET(session, WT_SESSION_EVICTION | WT_SESSION_INTERNAL) &&
      !WT_IS_ANY_METADATA(session->dhandle);

    if (F_ISSET(session, WT_SESSION_EVICTION))
        *snap_statep = __evict_snapshot_evict_thread(session, flagsp);
    /*
     * Without precise checkpoint the application thread's own snapshot is the bound. A transaction
     * in the final stages of commit or rollback has already released it; reconciling without a
     * snapshot then keeps detecting the last running transaction's updates simple.
     */
    else if (app_thread && !F_ISSET(S2C(session), WT_CONN_PRECISE_CHECKPOINT) &&
      F_ISSET(session->txn, WT_TXN_HAS_SNAPSHOT))
        WT_RET(__evict_snapshot_app(session, flagsp, snap_statep));
    /*
     * Under precise checkpoint the application thread must read under the checkpoint's snapshot
     * instead of its own. Only disaggregated storage does so for now.
     */
    else if (app_thread && F_ISSET(S2BT(session), WT_BTREE_DISAGGREGATED) &&
      __evict_ckpt_snapshot_usable(session))
        WT_RET(__evict_snapshot_app_ckpt(session, flagsp, snap_statep));
    /* Checkpoint reads under the snapshot it already holds, anything else has no bound. */
    else if (!WT_SESSION_BTREE_SYNC(session))
        FLD_SET(*flagsp, WT_REC_VISIBLE_NO_SNAPSHOT);

    WT_ASSERT(session,
      FLD_ISSET(*flagsp, WT_REC_VISIBLE_NO_SNAPSHOT) || F_ISSET(session->txn, WT_TXN_HAS_SNAPSHOT));

    /* We should not be trying to evict using a checkpoint-cursor transaction. */
    WT_ASSERT(session, !F_ISSET(session->txn, WT_TXN_IS_CHECKPOINT));

    return (0);
}

/*
 * __evict_reconcile --
 *     Reconcile the page for eviction.
 */
static int
__evict_reconcile(WT_SESSION_IMPL *session, WT_REF *ref, uint32_t evict_flags,
  WT_RECONCILE_TIMELINE *reconcile_timelinep)
{
    WT_BTREE *btree;
    WT_CONNECTION_IMPL *conn;
    WT_DECL_RET;
    WT_EVICT *evict;
    WT_EVICT_SNAPSHOT_STATE snap_state;
    uint32_t flags;
    bool closing;

    btree = S2BT(session);
    conn = S2C(session);
    flags = WT_REC_EVICT;
    closing = FLD_ISSET(evict_flags, WT_EVICT_CALL_CLOSING);

    evict = conn->evict;

    /*
     * Urgent eviction and forced eviction want two different behaviors for inefficient update
     * restore evictions, pass this flag so that reconciliation knows which to use.
     */
    if (FLD_ISSET(evict_flags, WT_EVICT_CALL_URGENT))
        LF_SET(WT_REC_CALL_URGENT);

    /*
     * If we have an exclusive lock (we're discarding the tree), assert there are no updates we
     * cannot read.
     */
    if (closing)
        LF_SET(WT_REC_EVICT_CALL_CLOSING | WT_REC_VISIBILITY_ERR);
    /*
     * Don't set any other flags for internal pages: there are no update lists to be saved and
     * restored, changes can't be written into the history store table, nor can we re-create
     * internal pages in memory.
     *
     * Don't set any other visibility flags for history store table as all the content is evictable.
     */
    else if (F_ISSET(ref, WT_REF_FLAG_INTERNAL) || WT_IS_HS(btree->dhandle))
        ;
    /* Always do update restore for in-memory btrees. */
    else if (F_ISSET(btree, WT_BTREE_IN_MEMORY))
        LF_SET(WT_REC_IN_MEMORY | WT_REC_SAVE_IMAGE_ALWAYS);
    /* For data store leaf pages, write the history to history store except for metadata. */
    else if (!WT_IS_ANY_METADATA(btree->dhandle)) {
        LF_SET(WT_REC_HS);

        /*
         * Scrub and we're supposed to or toss it in sometimes if we are in debugging mode.
         *
         * Note that don't scrub if checkpoint is running on the tree.
         */
        if (!WT_SESSION_BTREE_SYNC(session)) {
            bool can_scrub = (F_ISSET(evict, WT_EVICT_CACHE_SCRUB) ||
              (FLD_ISSET(conn->debug.flags, WT_CONN_DEBUG_EVICT_AGGRESSIVE_MODE) &&
                __wt_random(&session->rnd_random) % 3 == 0));

            /*
             * Scrub only if cache is under the clean eviction target or the page has high read
             * generation (the page is hot and we want to keep it in cache).
             */
            if (can_scrub &&
              (!__wt_evict_clean_needed(session, NULL) ||
                ref->page->read_gen > __evict_read_gen(session))) {
                LF_SET(WT_REC_SAVE_IMAGE_ALWAYS);
            }
        }
    }

    /*
     * We must do scrub dirty eviction for disaggregated storage btrees as we cannot read back the
     * evicted page until they are materialized.
     */
    if (!closing && ref->page->disagg_info != NULL) {
        /*
         * We should not evict dirty internal pages for disaggregated storage as they cannot be
         * recreated in-memory and it doesn't effectively reduce cache usage.
         */
        WT_ASSERT_ALWAYS(session, F_ISSET(ref, WT_REF_FLAG_LEAF),
          "Evicting dirty internal pages for disaggregated storage is not allowed.");
        LF_SET(WT_REC_SAVE_IMAGE_ALWAYS);
    }

    /*
     * If checkpoint is running concurrently, set the checkpoint running flag and we will abort the
     * eviction if we detect any updates without timestamps.
     */
    if (__wt_atomic_load_bool_v_relaxed(&conn->txn_global.checkpoint_running))
        LF_SET(WT_REC_CHECKPOINT_RUNNING);

    WT_RET(__evict_snapshot_setup(session, &flags, &snap_state));

    /* Force read-committed isolation if we set up a snapshot to reconcile under. */
    if (snap_state != WT_EVICT_SNAP_NONE)
        WT_WITH_TXN_ISOLATION(session, WT_ISO_READ_COMMITTED,
          ret = __wt_reconcile(session, ref, NULL, flags, reconcile_timelinep));
    else
        ret = __wt_reconcile(session, ref, NULL, flags, reconcile_timelinep);

    if (ret != 0)
        WT_STAT_CONN_INCR(session, eviction_fail_in_reconciliation);

    /* Tear down the snapshot we set up. */
    __evict_snapshot_teardown(session, snap_state);

    WT_RET(ret);

    /*
     * Success: assert that the page is clean or reconciliation was configured to save updates.
     */
    WT_ASSERT(session,
      !__wt_page_is_modified(ref->page) || LF_ISSET(WT_REC_HS | WT_REC_IN_MEMORY) ||
        WT_IS_ANY_METADATA(btree->dhandle));

    return (0);
}

#ifdef HAVE_UNITTEST
const WT_PAGE_HEADER *
__ut_evict_page_disagg_image(WT_PAGE *page)
{
    return (__evict_page_disagg_image(page));
}

WTI_EVICT_VICTIM_REASON
__ut_evict_page_victim_cache_eligible(
  WT_SESSION_IMPL *session, WT_REF *ref, const WT_PAGE_HEADER **diskp)
{
    return (__evict_page_victim_cache_eligible(session, ref, diskp));
}

const char *
__ut_evict_page_victim_cache_reason_str(WTI_EVICT_VICTIM_REASON reason)
{
    return (__evict_page_victim_cache_reason_str(reason));
}
#endif
