/*-
 * Public Domain 2014-present MongoDB, Inc.
 * Public Domain 2008-2014 WiredTiger, Inc.
 *
 * This is free and unencumbered software released into the public domain.
 *
 * Anyone is free to copy, modify, publish, use, compile, sell, or
 * distribute this software, either in source code form or as a compiled
 * binary, for any purpose, commercial or non-commercial, and by any
 * means.
 *
 * In jurisdictions that recognize copyright laws, the author or authors
 * of this software dedicate any and all copyright interest in the
 * software to the public domain. We make this dedication for the benefit
 * of the public at large and to the detriment of our heirs and
 * successors. We intend this dedication to be an overt act of
 * relinquishment in perpetuity of all present and future rights to this
 * software under copyright law.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include "format.h"

/*
 * timestamp_minimum_committed_int --
 *     Return the timestamp lesser than the minimum of in-use committed timestamps.
 */
static wt_timestamp_t
timestamp_minimum_committed_int(bool stepdown)
{
    TINFO **tlp;
    wt_timestamp_t commit_ts, ts;

    if (GV(RUNS_PREDICTABLE_REPLAY))
        return replay_maximum_committed();

    /* A barrier additionally prevents using cache values here. */
    ts = __wt_atomic_load_uint64_acquire(&g.timestamp);
    if (tinfo_list != NULL)
        for (tlp = tinfo_list; *tlp != NULL; ++tlp) {
            /*
             * A held prepare resolves above the step-down timestamp once the role change is done,
             * and a worker that has not written cannot commit a write at or below it.
             */
            if (stepdown && ((*tlp)->stepdown_held || !(*tlp)->txn_wrote))
                continue;
            /*
             * Mirror verification can publish a timestamp greater than the worker's last commit,
             * allowing stable to advance past that commit. When this acquire load observes the
             * verifier's release store, it orders the completed commit before the stable timestamp
             * update based on that value.
             */
            commit_ts = __wt_atomic_load_uint64_acquire(&(*tlp)->commit_ts);
            /*
             * We can't calculate a useful minimum in-use timestamp if a thread hasn't yet set its
             * last-used commit timestamp, that thread might be about to use a commit timestamp in
             * the range we'd return.
             */
            if (commit_ts == WT_TS_NONE)
                return (WT_TS_NONE);
            if (commit_ts < ts)
                ts = commit_ts;
        }

    /* Return one less than the minimum in-use timestamp. */
    return (ts - 1);
}

/*
 * timestamp_minimum_committed --
 *     Return the commit timestamp limit for ordinary timestamp selection.
 */
wt_timestamp_t
timestamp_minimum_committed(void)
{
    return (timestamp_minimum_committed_int(false));
}

/*
 * timestamp_minimum_committed_for_stepdown --
 *     Return the drain limit while excluding prepares held across the step-down.
 */
wt_timestamp_t
timestamp_minimum_committed_for_stepdown(void)
{
    wt_timestamp_t ts;

    testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
    ts = timestamp_minimum_committed_int(true);
    testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
    return (ts);
}

/*
 * timestamp_sync_threads_commit_ts --
 *     Advance each ops thread's recorded last-used commit timestamp to g.timestamp. Callers must
 *     ensure ops threads are quiescent (e.g. between operations() runs); this is used during disagg
 *     role switch so the next timestamp_once advances stable past all in-memory follower commits.
 */
void
timestamp_sync_threads_commit_ts(void)
{
    TINFO **tlp;
    wt_timestamp_t ts;

    /*
     * Workers committed up to g.timestamp (atomic post-increment, so g.timestamp equals the last
     * used value). timestamp_minimum_committed() returns g.timestamp-1, which would leave the final
     * committed timestamp uncovered by stable. Bump by one so stable lands exactly at the last used
     * timestamp.
     */
    __wt_atomic_add_uint64_v(&g.timestamp, 1);

    if (tinfo_list == NULL)
        return;

    ts = __wt_atomic_load_uint64_acquire(&g.timestamp);
    for (tlp = tinfo_list; *tlp != NULL; ++tlp)
        __wt_atomic_store_uint64_release(&(*tlp)->commit_ts, ts);
}

/*
 * timestamp_query --
 *     Query a timestamp.
 */
int
timestamp_query(const char *query, wt_timestamp_t *tsp)
{
    WT_CONNECTION *conn;
    WT_DECL_RET;
    char tsbuf[WT_TS_HEX_STRING_SIZE];

    conn = g.wts_conn;

    ret = conn->query_timestamp(conn, tsbuf, query);
    if (ret == 0)
        *tsp = testutil_timestamp_parse(tsbuf);
    return (ret);
}

/*
 * timestamp_init --
 *     Set the timestamp on open to the recovery or stable timestamp, or some non-zero value.
 */
void
timestamp_init(void)
{
    testutil_check(timestamp_query("get=recovery", &g.timestamp));
    if (g.reopen)
        g.timestamp = WT_MAX(g.timestamp, g.stable_timestamp);
    if (g.timestamp == WT_TS_NONE)
        g.timestamp = MIN_TIMESTAMP;
    if (g.reopen && disagg_is_multi_node())
        g.reopen_timestamp = g.timestamp;
}

/*
 * timestamp_once --
 *     Update the timestamp once.
 */
void
timestamp_once(WT_SESSION *session, bool allow_lag, bool final)
{
    timestamp_once_internal(session, allow_lag, final, TIMESTAMP_STABLE | TIMESTAMP_OLDEST);
}

/*
 * timestamp_once_internal --
 *     Update the selected timestamps once.
 */
void
timestamp_once_internal(WT_SESSION *session, bool allow_lag, bool final, uint32_t flags)
{
    static const char *oldest_timestamp_str = "oldest_timestamp=";
    static const char *stable_timestamp_str = "stable_timestamp=";
    WT_CONNECTION *conn;
    wt_timestamp_t lag, oldest_timestamp, stable_timestamp, stop_timestamp;
    char buf[WT_TS_HEX_STRING_SIZE * 2 + 64];

    /* Ensure timestamps are used. */
    testutil_assert(g.transaction_timestamps_config);
    testutil_assert(session != NULL);
    testutil_assert(LF_ISSET(TIMESTAMP_OLDEST | TIMESTAMP_STABLE));

    conn = g.wts_conn;

    /* Get the maximum not-in-use timestamp, noting that it may not be set. */
    oldest_timestamp = stable_timestamp = timestamp_minimum_committed();
    if (oldest_timestamp == WT_TS_NONE)
        return;

    if (GV(RUNS_PREDICTABLE_REPLAY)) {
        /*
         * For predictable replay, our end state is to have the stable timestamp represent a precise
         * number of operations.
         */
        stop_timestamp = __wt_atomic_load_uint64_acquire(&g.stop_timestamp);
        if (stable_timestamp > stop_timestamp && stop_timestamp != WT_TS_NONE)
            stable_timestamp = stop_timestamp;

        /*
         * For predictable replay, we need the oldest timestamp to lag when the process exits. That
         * allows two runs that finish with stable timestamps in the same ballpark to be compared.
         */
        if (stable_timestamp > 10 * WT_THOUSAND)
            oldest_timestamp = WT_MAX(stable_timestamp - 10 * WT_THOUSAND, g.oldest_timestamp);
        else
            oldest_timestamp = stable_timestamp / 2;
    } else if (!final) {
        /*
         * If lag is permitted, update the oldest timestamp halfway to the largest timestamp that's
         * no longer in use.
         */
        if (allow_lag)
            oldest_timestamp -= (oldest_timestamp - g.oldest_timestamp) / 2;

        /*
         * Under precise checkpoint this thread ticks every few milliseconds and the halving above
         * converges to a near-zero gap between oldest and stable, so snap_repeat's historical reads
         * age out almost immediately and repeatable-read verification is silently lost. Trail
         * oldest behind stable far enough that recorded operations stay readable, never moving
         * oldest backwards: populate and role-switch callers pin oldest to stable.
         */
        lag = snap_repeat_ts_span();
        if (allow_lag && GV(PRECISE_CHECKPOINT) && stable_timestamp > lag)
            oldest_timestamp = WT_MAX(stable_timestamp - lag, g.oldest_timestamp);
    }

    if (LF_ISSET(TIMESTAMP_OLDEST) && !LF_ISSET(TIMESTAMP_STABLE))
        oldest_timestamp = WT_MIN(oldest_timestamp, g.stable_timestamp);

    testutil_snprintf(buf, sizeof(buf), "%s%" PRIx64 ",%s%" PRIx64, oldest_timestamp_str,
      LF_ISSET(TIMESTAMP_OLDEST) ? oldest_timestamp : g.oldest_timestamp, stable_timestamp_str,
      LF_ISSET(TIMESTAMP_STABLE) ? stable_timestamp : g.stable_timestamp);

    testutil_check(conn->set_timestamp(conn, buf));

    if (LF_ISSET(TIMESTAMP_OLDEST))
        g.oldest_timestamp = oldest_timestamp;
    if (LF_ISSET(TIMESTAMP_STABLE))
        g.stable_timestamp = stable_timestamp;

    if (FLD_ISSET(g.trace_flags, TRACE_TIMESTAMP))
        trace_msg(session, "set ts oldest=%" PRIu64 ", stable=%" PRIu64, g.oldest_timestamp,
          g.stable_timestamp);
}

/*
 * timestamp --
 *     Periodically update the oldest timestamp.
 */
WT_THREAD_RET
timestamp(void *arg)
{
    SAP sap;
    WT_CONNECTION *conn;
    WT_SESSION *session;

    (void)arg; /* Unused argument */

    conn = g.wts_conn;

    /* Locks need session */
    memset(&sap, 0, sizeof(sap));
    wt_wrap_open_session(conn, &sap, NULL, NULL, &session);

    /*
     * Update the oldest and stable timestamps at least once every 15 seconds. For predictable
     * replay, update at a much faster pace. We can't afford to get behind because that means more
     * rollback errors, and we don't have the luxury of giving up on an operation that has rolled
     * back.
     */
    while (!g.workers_finished && !__wt_atomic_load_bool_v_relaxed(&g.timestamp_quit)) {
        if (!GV(RUNS_PREDICTABLE_REPLAY)) {
            /*
             * Under precise checkpoint, eviction can only write pages whose updates are at or below
             * the stable timestamp. A long gap between stable timestamp advances lets dirty pages
             * accumulate above-stable writes faster than eviction can drain them, increasing the
             * risk of cache pressure. Sleep 0-9ms to keep the interval short.
             */
            if (GV(PRECISE_CHECKPOINT))
                __wt_sleep(0, rng(&g.extra_rnd) % (10 * WT_THOUSAND));
            else
                random_sleep(&g.extra_rnd, 15);
        } else {
            if ((rng(&g.extra_rnd) & 0x1) == 1)
                __wt_yield();
            else
                __wt_sleep(0, 10 * WT_THOUSAND);
        }
        timestamp_once(session, !GV(RUNS_PREDICTABLE_REPLAY), false);
    }

    wt_wrap_close_session(session);
    return (WT_THREAD_RET_VALUE);
}

/*
 * timestamp_teardown --
 *     Wrap up timestamp operations.
 */
void
timestamp_teardown(WT_SESSION *session)
{
    /*
     * Do a final bump of the oldest and stable timestamps, otherwise recent operations can prevent
     * verify from running.
     */
    timestamp_once(session, false, true);
}
