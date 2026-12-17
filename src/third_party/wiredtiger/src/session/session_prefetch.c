/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

/*
 * __wt_session_prefetch_check --
 *     Check if pre-fetching should be triggered for a given ref. Pre-fetching is skipped for
 *     internal sessions, internal pages, special btree handles, an overwhelmed prefetch queue, and
 *     cursors that have not yet read enough pages from disk to justify it. Internal pages are
 *     excluded because identifying which leaf pages to preload from an internal page traversal is
 *     non-trivial. A session that has declared a scan skips the two checks that only exist to guess
 *     at what it has already stated. A cursor's pre-fetch setting, passed in the read flags,
 *     overrides the session's setting.
 */
bool
__wt_session_prefetch_check(WT_SESSION_IMPL *session, WT_PREFETCH *pf, WT_REF *ref, uint32_t flags)
{
    bool scan;

    if (LF_ISSET(WT_READ_PREFETCH_DISABLED))
        return (false);
    if (!LF_ISSET(WT_READ_PREFETCH_ENABLED) && !F_ISSET(session, WT_SESSION_PREFETCH_ENABLED))
        return (false);

    /* The scan hint stays per session: callers declare it, and no cursor ever updates it. */
    scan = session->prefetch_scan_hint;

    WT_STAT_CONN_INCR(session, prefetch_attempts);

    if (__wt_tsan_suppress_load_uint64(&S2C(session)->prefetch.queue_count) >
      WT_MAX_PREFETCH_QUEUE) {
        WT_STAT_CONN_INCR(session, prefetch_skipped_queue_full);
        return (false);
    }

    if (F_ISSET(session, WT_SESSION_INTERNAL) && !scan) {
        WT_STAT_CONN_INCR(session, prefetch_skipped_internal_session);
        return (false);
    }

    if (F_ISSET(ref, WT_REF_FLAG_INTERNAL)) {
        WT_STAT_CONN_INCR(session, prefetch_skipped_internal_page);
        return (false);
    }

    if (F_ISSET(S2BT(session), WT_BTREE_SPECIAL_FLAGS) &&
      !F_ISSET(S2BT(session), WT_BTREE_VERIFY)) {
        WT_STAT_CONN_INCR(session, prefetch_skipped_special_handle);
        return (false);
    }

    if (pf->prefetch_disk_read_count == 1)
        WT_STAT_CONN_INCR(session, prefetch_disk_one);

    if (pf->prefetch_disk_read_count < 2 && !scan) {
        WT_STAT_CONN_INCR(session, prefetch_skipped_disk_read_count);
        return (false);
    }

    WT_STAT_CONN_INCR(session, prefetch_attempts_succeeded);

    return (true);
}
