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
#include <poll.h>
#include <sys/mman.h>

/*
 * disagg_redirect_output --
 *     Redirect output to a file in the run directory, unless running quietly.
 */
static void
disagg_redirect_output(const char *output_file)
{
    char path[256];

    testutil_snprintf(path, sizeof(path), "%s/%s", g.home, output_file);

    printf("===> Output will be written to %s\n", path);
    printf("     (If you want to watch live, run: tail -f %s)\n\n", path);
    fflush(stdout);

    if (freopen(path, "w", stdout) == NULL)
        testutil_die(errno, "freopen stdout %s", path);
    if (dup2(fileno(stdout), fileno(stderr)) == -1)
        testutil_die(errno, "dup2 stderr->stdout");

    __wt_stream_set_no_buffer(stdout);
    __wt_stream_set_no_buffer(stderr);
}

/*
 * disagg_teardown_multi_node --
 *     Wait for and clean up any follower processes if we're in multi-node disagg mode.
 */
void
disagg_teardown_multi_node(void)
{
    if (!disagg_is_multi_node())
        return;

    if (g.follower_pid > 0) { /* Parent: leader */
        /* Wait for the follower process to exit. */
        track("Waiting for follower to finish execution.", 0ULL);
        testutil_timeout_wait(720, g.follower_pid);
        g.follower_pid = 0;
    }
    close(g.disagg_multi_sync_socket);
    testutil_check(munmap(g.disagg_multi_db_hash, sizeof(DISAGG_MULTI_DB_HASH)));
    g.disagg_multi_db_hash = NULL;
}

/*
 * disagg_setup_multi_node --
 *     Set up the environment for multi-node disagg, forking follower processes as needed.
 */
void
disagg_setup_multi_node(void)
{
    pid_t pid;
    int sv[2];
    char follower_home[256];

    if (!disagg_is_multi_node())
        return;

    testutil_snprintf(follower_home, sizeof(follower_home), "%s/follower", g.home);
    memset(&g.checkpoint_metadata, 0, sizeof(g.checkpoint_metadata));

    /*
     * Create required dir before forking to avoid parent/child races. Skip on reopen, since the run
     * directories already exist.
     */
    if (!g.reopen) {
        testutil_recreate_dir(g.home);
        testutil_mkdir(follower_home);
    }

    /* Initialize a shared page log directory path for all nodes. */
    testutil_snprintf(g.home_page_log, sizeof(g.home_page_log), "%s", g.home);
    /*
     * Allocate a shared memory region to hold hash values shared between leader and follower
     * processes, used by disagg multi node tests to validate data consistency.
     */
    g.disagg_multi_db_hash = mmap(NULL, sizeof(DISAGG_MULTI_DB_HASH), PROT_READ | PROT_WRITE,
      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    testutil_assert_errno(g.disagg_multi_db_hash != MAP_FAILED);

    /* Create a socket pair for leader-follower synchronization.*/
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == -1)
        testutil_die(errno, "Failed to create socket pair for leader-follower sync");

    fflush(NULL);
    pid = fork();
    testutil_assert_errno(pid >= 0);
    if (pid == 0) { /* Child: follower */
        progname = "t[follower]";
        config_single(NULL, "disagg.mode=follower", true);
        path_setup(follower_home);
        disagg_redirect_output("follower.out");
        close(sv[0]);
        g.disagg_multi_sync_socket = sv[1];
    } else { /* Parent: leader */
        progname = "t[leader]";
        config_single(NULL, "disagg.mode=leader", true);
        disagg_redirect_output("leader.out");
        close(sv[1]);
        g.disagg_multi_sync_socket = sv[0];
    }

    g.follower_pid = pid;
}

/*
 * disagg_multi_sync_point --
 *     Synchronization point in disagg multi-node setup for leader-follower. The wait is bounded: if
 *     the other process never arrives (its workers are stalled), waiting forever would surface only
 *     as a silent CI idle-timeout with no diagnostics, so dump state and abort instead.
 */
static void
disagg_multi_sync_point(WT_SESSION *session)
{
    struct pollfd pfd;
    char send = 'S'; /* S for sync */
    int ret;
    char recv;

    /* Signal from leader or follower to synchronize. */
    if (write(g.disagg_multi_sync_socket, &send, 1) != 1)
        testutil_die(errno, "disagg_multi_sync_point: write");

    track("Reached sync point. Waiting for other process...", 0ULL);

    /* Wait for synchronization signal from the other process, with a 5-minute bound. */
    pfd.fd = g.disagg_multi_sync_socket;
    pfd.events = POLLIN;
    do {
        ret = poll(&pfd, 1, 5 * 60 * WT_THOUSAND);
    } while (ret == -1 && errno == EINTR);

    if (ret == 1) {
        if (read(g.disagg_multi_sync_socket, &recv, 1) != 1)
            testutil_die(errno, "disagg_multi_sync_point: wrong read content");
        return;
    }
    if (ret == -1)
        testutil_die(errno, "disagg_multi_sync_point: poll failure");

    abort_with_state_dump(
      session->connection, "multi-node sync point not reached within 5 minutes");
}

/*
 * disagg_sync_multi_node --
 *     Synchronization point in disagg multi-node setup for leader-follower data validation.
 */
void
disagg_sync_multi_node(WT_SESSION *session)
{
    uint64_t hash = 0;
    if (!disagg_is_multi_node())
        return;

    if (GV(DISAGG_MULTI_VALIDATION)) {
        hash = checksum_database(session);
        if (g.disagg_leader)
            g.disagg_multi_db_hash->leader_hash = hash;
        else
            g.disagg_multi_db_hash->follower_hash = hash;
    }

    /* Initial synchronization between leader and follower processes. */
    disagg_multi_sync_point(session);

    if (GV(DISAGG_MULTI_VALIDATION)) {
        /*
         * If there's a mismatch, then we're going to assert. Before we do, preserve the state of
         * ingest and stable tables.
         */

        bool hash_match =
          g.disagg_multi_db_hash->leader_hash == g.disagg_multi_db_hash->follower_hash;
        if (!hash_match && GV(DISAGG_PRESERVE))
            testutil_disagg_preserve(session->connection, "preserve", g.stable_timestamp);

        /* Exit synchronization between leader and follower processes. */
        disagg_multi_sync_point(session);

        /* Assert after sync point to ensure both nodes have preserved the data. */
        testutil_assert(hash_match);
    }
}

/*
 * disagg_is_multi_node --
 *     Return true if disagg is configured for multi-node.
 */
bool
disagg_is_multi_node(void)
{
    const char *page_log;
    bool disagg_enabled;

    page_log = GVS(DISAGG_PAGE_LOG);
    disagg_enabled = (strcmp(page_log, "off") != 0 && strcmp(page_log, "none") != 0);

    return (disagg_enabled && GV(DISAGG_MULTI));
}

/*
 * disagg_is_mode_switch --
 *     Check if disagg is configured to use "switch" mode.
 */
bool
disagg_is_mode_switch(void)
{
    return (g.disagg_storage_config && strcmp(GVS(DISAGG_MODE), "switch") == 0);
}

/*
 * stepdown_workers_drained --
 *     Return true once every worker's most recent commit is past step_down_ts, proving no worker
 *     can commit at or below the boundary again. Only commits the workers have completed count:
 *     querying WT's all_durable would miss a timestamp a worker has allocated but not yet given to
 *     timestamp_transaction, letting the drain finish early and that commit land behind stable.
 *     Timer-based runs are required (enforced at configuration): a worker that exhausts its
 *     operation count stops committing and would stall the drain.
 */
static bool
stepdown_workers_drained(wt_timestamp_t step_down_ts)
{
    return (timestamp_minimum_committed_for_stepdown() >= step_down_ts);
}

/*
 * stepdown_writers_paused --
 *     Return true once every worker has acknowledged the write pause. An acknowledgment is only
 *     published with no transaction in flight, so once all workers have acknowledged, no write is
 *     in progress and none can start until the pause is lifted. A worker holding a prepare until
 *     the role change cannot resume until the pause lifts, so it counts as acknowledged.
 */
static bool
stepdown_writers_paused(void)
{
    TINFO **tlp;
    bool paused;

    if (tinfo_list == NULL)
        return (true);
    paused = true;
    testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
    for (tlp = tinfo_list; *tlp != NULL; ++tlp)
        if (!(*tlp)->stepdown_held && !__wt_atomic_load_bool_v_acquire(&(*tlp)->pause_ack)) {
            paused = false;
            break;
        }
    testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
    return (paused);
}

/*
 * disagg_stepdown_resolution_paused --
 *     Return whether prepares may be held, so a reader blocked on one should give up.
 */
bool
disagg_stepdown_resolution_paused(void)
{
    bool paused;

    if (!g.stepdown_prepare_enabled)
        return (false);
    testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
    paused = g.stepdown_in_progress;
    testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
    return (paused);
}

/*
 * disagg_stepdown_hold_prepared --
 *     Optionally keep a prepared transaction open until the step-down timestamp is set or until the
 *     reconfiguration is done. Return whether the transaction overlaps the step-down and must
 *     resolve above its timestamp.
 */
bool
disagg_stepdown_hold_prepared(TINFO *tinfo)
{
    u_int cap;
    bool hold, released, straddler, until_role_change;

    if (!g.stepdown_prepare_enabled)
        return (false);

    /*
     * Workers prepare often, so bound the holders per step-down to a quarter of the workers, half
     * of them before the timestamp, and let the rest keep up the write load.
     */
    cap = WT_MAX(1, GV(RUNS_THREADS) / 4);
    testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
    straddler = g.stepdown_ts != 0 && tinfo->prepare_ts <= g.stepdown_ts;
    hold = g.stepdown_in_progress &&
      g.stepdown_held_count < (g.stepdown_ts == 0 ? WT_MAX(1, cap / 2) : cap) &&
      mmrand(&tinfo->data_rnd, 1, 4) == 1;
    /*
     * A prepare taken before the timestamp releases either once the timestamp is set, resolving on
     * the leader, or once the role change is done; one taken after it can only do the latter.
     */
    until_role_change = g.stepdown_ts != 0 || mmrand(&tinfo->data_rnd, 1, 2) == 1;
    /*
     * Only a holder waiting for the role change is excluded from the drain and counted as paused. A
     * holder releasing at the timestamp resolves before the pause and is waited for like any
     * writer.
     */
    if (hold) {
        ++g.stepdown_held_count;
        tinfo->stepdown_held = until_role_change;
    }
    testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
    if (!hold)
        return (straddler);

    /* The pause acknowledgment protocol keeps a resolution from overlapping the reconfiguration. */
    for (;;) {
        __wt_sleep(0, 10 * WT_THOUSAND);
        testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
        released = !g.stepdown_in_progress || (!until_role_change && g.stepdown_ts != 0);
        if (released)
            tinfo->stepdown_held = false;
        testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
        if (released)
            return (true);
    }
}

/*
 * stepdown_pause_worker_writes --
 *     Pause worker writes. Clear any stale acknowledgment first so the wait below only sees
 *     acknowledgments published after the pause was raised; workers only publish while the pause is
 *     set, so the clear cannot race a concurrent acknowledgment.
 */
static void
stepdown_pause_worker_writes(void)
{
    TINFO **tlp;

    if (tinfo_list != NULL)
        for (tlp = tinfo_list; *tlp != NULL; ++tlp)
            __wt_atomic_store_bool_v_release(&(*tlp)->pause_ack, false);
    __wt_atomic_store_bool_v_release(&g.stepdown_pause_writes, true);
}

/*
 * disagg_stepdown_drain_dump_stragglers --
 *     On drain timeout, dump each worker's last published commit timestamp relative to step_down_ts
 *     so a genuinely hung worker can be told apart from one still slowly committing under load.
 */
static void
disagg_stepdown_drain_dump_stragglers(wt_timestamp_t step_down_ts)
{
    TINFO **tlp;
    wt_timestamp_t commit_ts;

    if (tinfo_list == NULL)
        return;
    for (tlp = tinfo_list; *tlp != NULL; ++tlp) {
        commit_ts = __wt_atomic_load_uint64_acquire(&(*tlp)->commit_ts);
        if (commit_ts == WT_TS_NONE || commit_ts < step_down_ts)
            track_msg("[stepdown] straggler: thread %d commit_ts=%" PRIu64 " (step_down_ts=%" PRIu64
                      ")",
              (*tlp)->id, commit_ts, step_down_ts);
    }
}

/* !!!
 * disagg_async_stepdown --
 *     Perform an async step-down while worker threads are still live:
 *     1. Stop the checkpoint and timestamp threads so they cannot interfere.
 *     2. Write lock: capture step_down_ts, advance g.timestamp past it, and notify WT via
 *        set_timestamp(step_down_timestamp) - all under the lock so WT begins enforcing the
 *        boundary before any new timestamps are handed out. WT rolls back in-flight write
 *        transactions while setting the stepdown_ts; threads unblocked from the write lock get ts
 *        values > step_down_ts.
 *     3. Drain: wait until every worker has committed or rolled back at or below step_down_ts,
 *        except prepares held open across the step-down.
 *     4. Let the workers keep writing above the boundary for a window, exercising post-step-down
 *        leader writes.
 *     5. Pause worker writes and wait for every worker to acknowledge or park while prepared.
 *     6. Pin stable at step_down_ts and take the step-down checkpoint.
 *     7. Reconfigure to follower, read the latest checkpoint, then release the held prepares and
 *        the writers.
 */
void
disagg_async_stepdown(wt_thread_t *checkpoint_tid, wt_thread_t *timestamp_tid)
{
    SAP sap;
    WT_SESSION *session;
    wt_timestamp_t stable_after, step_down_ts;
    uint64_t drain_polls;
    char config[128];

    memset(&sap, 0, sizeof(sap));
    wt_wrap_open_session(g.wts_conn, &sap, NULL, NULL, &session);

    track_msg("[stepdown] stopping checkpoint and timestamp threads");

    /*
     * Stop the checkpoint thread before notifying WT. An uncontrolled checkpoint taken after
     * notification could land stable at the wrong boundary.
     */
    if (g.checkpoint_config == CHECKPOINT_ON) {
        __wt_atomic_store_bool_v_relaxed(&g.checkpoint_quit, true);
        testutil_check(__wt_thread_join(NULL, checkpoint_tid));
    }

    /*
     * Stop the timestamp thread before notifying WT. It must not advance stable past step_down_ts
     * after we pin it below.
     */
    if (g.transaction_timestamps_config) {
        __wt_atomic_store_bool_v_relaxed(&g.timestamp_quit, true);
        testutil_check(__wt_thread_join(NULL, timestamp_tid));
    }

    /*
     * Announce the step-down a little ahead of the timestamp so some prepares taken before it are
     * still open when it is set.
     */
    if (g.stepdown_prepare_enabled) {
        testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
        g.stepdown_in_progress = true;
        g.stepdown_ts = 0;
        g.stepdown_held_count = 0;
        testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
        __wt_sleep(2, 0);
    }

    /*
     * Write lock: prevents any new timestamp from being allocated while we capture step_down_ts,
     * bump g.timestamp past it, and notify WT. Holding the lock through the set_timestamp call
     * ensures WT begins enforcing the boundary before any new allocations are handed out. Threads
     * currently holding the read lock (mid-allocation) finish first; threads waiting for the read
     * lock unblock after we release and get ts values strictly above step_down_ts.
     */
    lock_writelock(session, &g.timestamp_lock);
    step_down_ts = g.timestamp;
    /*
     * Reserve step_down_ts + 1 and step_down_ts + 2 as a gap; all allocations now yield ts >
     * step_down_ts.
     */
    g.timestamp += 2;
    testutil_snprintf(config, sizeof(config), "step_down_timestamp=%" PRIx64, step_down_ts);
    testutil_check(g.wts_conn->set_timestamp(g.wts_conn, config));
    testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
    g.stepdown_ts = step_down_ts;
    testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
    lock_writeunlock(session, &g.timestamp_lock);

    track_msg(
      "[stepdown] notified WT at ts=%" PRIu64 "; draining in-flight transactions", step_down_ts);

    /*
     * Drain: wait until every in-flight transaction at or below step_down_ts has committed or been
     * rolled back. A worker that grabbed a commit timestamp before the boundary but is still
     * inside WT's commit path (e.g. stalled making room in a full cache) holds up the whole drain,
     * so the budget has to cover a slow commit under load, not just message latency. Timeout after
     * 120 seconds; a permanently hung worker is caught by the 15-minute abort in the outer spin
     * loop.
     */
    for (drain_polls = 120 * WT_THOUSAND / 250; drain_polls > 0; --drain_polls) {
        if (stepdown_workers_drained(step_down_ts))
            break;
        __wt_sleep(0, 250 * WT_THOUSAND);
    }
    if (drain_polls == 0)
        disagg_stepdown_drain_dump_stragglers(step_down_ts);
    testutil_assertfmt(
      drain_polls > 0, "step-down drain timed out at step_down_ts=%" PRIu64, step_down_ts);
    track_msg("[stepdown] drain complete after %" PRIu64 "ms",
      (120 * WT_THOUSAND / 250 - drain_polls) * 250);

    /*
     * Let the workers keep writing above the boundary for a window: post-step-down leader writes
     * are routed either to ingest or to both and this exercises either one of the configurations
     * before the checkpoint.
     */
    track_msg("[stepdown] post-drain ingest write window");
    __wt_sleep(DISAGG_STEPDOWN_INGEST_WINDOW_SEC, 0);

    /*
     * Pause worker writes and wait until every worker acknowledges with no transaction in flight or
     * is holding a prepare, guaranteeing no writer is dirtying the cache during the checkpoint or
     * active across the reconfiguration.
     */
    track_msg("[stepdown] pausing worker writes");
    stepdown_pause_worker_writes();
    for (drain_polls = 60 * WT_THOUSAND / 250; drain_polls > 0; --drain_polls) {
        if (stepdown_writers_paused())
            break;
        __wt_sleep(0, 250 * WT_THOUSAND);
    }
    testutil_assertfmt(
      drain_polls > 0, "step-down write pause timed out at step_down_ts=%" PRIu64, step_down_ts);
    track_msg(
      "[stepdown] writes paused after %" PRIu64 "ms", (60 * WT_THOUSAND / 250 - drain_polls) * 250);

    /*
     * Pin stable at exactly step_down_ts. The subsequent checkpoint captures exactly this boundary.
     */
    testutil_snprintf(config, sizeof(config), "stable_timestamp=%" PRIx64, step_down_ts);
    testutil_check(g.wts_conn->set_timestamp(g.wts_conn, config));
    g.stable_timestamp = step_down_ts;

    track_msg("[stepdown] taking step-down checkpoint");
    testutil_check(session->checkpoint(session, NULL));

    testutil_check(timestamp_query("get=stable", &stable_after));
    testutil_assertfmt(stable_after == step_down_ts,
      "step-down checkpoint: stable=%" PRIu64 " != step_down_ts=%" PRIu64, stable_after,
      step_down_ts);
    track_msg("[stepdown] checkpoint verified");

    /*
     * Reset the leader-side KEK push history. This races with disagg_key_rotation() appending to or
     * reading the same history on its own thread; both sides serialize on key_push_lock.
     */
    disagg_key_history_clear();

    /* Complete the role transition while the workers are read-only. */
    track_msg("[role change] leader -> follower (async)");
    __wt_atomic_store_bool_v_release(&g.disagg_leader, false);
    testutil_check(g.wts_conn->reconfigure(g.wts_conn, "disaggregated=(role=follower)"));

    /*
     * Pick up the latest checkpoint while workers are still paused; it reconfigures the connection.
     */
    follower_read_latest_checkpoint();

    /* Release the held prepares and the writers; they now run as follower writes into ingest. */
    if (g.stepdown_prepare_enabled) {
        testutil_check(pthread_mutex_lock(&g.stepdown_mutex));
        g.stepdown_in_progress = false;
        testutil_check(pthread_mutex_unlock(&g.stepdown_mutex));
    }
    __wt_atomic_store_bool_v_release(&g.stepdown_pause_writes, false);

    /* Reset the quit flags now that the threads are joined. */
    __wt_atomic_store_bool_v_relaxed(&g.checkpoint_quit, false);
    __wt_atomic_store_bool_v_relaxed(&g.timestamp_quit, false);

    wt_wrap_close_session(session);
}

/*
 * disagg_stepdown_thread --
 *     Thread wrapper for disagg_async_stepdown(). Runs the step-down in the background so the
 *     operations() spin loop continues ticking (track_ops) while the drain proceeds. Sets
 *     args->done under a release barrier once the step-down and role transition are complete.
 */
WT_THREAD_RET
disagg_stepdown_thread(void *arg)
{
    STEPDOWN_ARGS *args;

    args = (STEPDOWN_ARGS *)arg;
    disagg_async_stepdown(args->checkpoint_tid, args->timestamp_tid);
    __wt_atomic_store_bool_v_release(&args->done, true);
    return (WT_THREAD_RET_VALUE);
}

/*
 * disagg_switch_roles --
 *     Toggle the current disagg role between "leader" and "follower". With async step-down the
 *     leader -> follower transition happens inside operations(), so this only performs step-up.
 */
void
disagg_switch_roles(void)
{
    SAP sap;
    WT_SESSION *session;

    memset(&sap, 0, sizeof(sap));
    wt_wrap_open_session(g.wts_conn, &sap, NULL, NULL, &session);

    /* Perform step-up or step-down. */
    __wt_atomic_store_bool_v_release(&g.disagg_leader, !g.disagg_leader);

    if (!g.disagg_leader) {
        /* Stepping down: [leader -> follower]. */

        /*
         * The async path completes the step-down inside operations() (the background step-down
         * thread reconfigures to follower and flips g.disagg_leader), so only the synchronous path
         * steps down here.
         */
        testutil_assert(!GV(DISAGG_STEPDOWN_ASYNC));

        /*
         * Reset the leader-side KEK push history. The async path clears it itself inside
         * disagg_async_stepdown(); this is the synchronous path's counterpart.
         */
        disagg_key_history_clear();

        track_msg("[role change] leader -> follower (sync)");
        timestamp_sync_threads_commit_ts();
        timestamp_once(session, false, false);
        testutil_check(session->checkpoint(session, NULL));
        testutil_check(g.wts_conn->reconfigure(g.wts_conn, "disaggregated=(role=follower)"));
        follower_read_latest_checkpoint();
        wts_prepare_discover(g.wts_conn);
    } else {
        /* Stepping up: [follower -> leader] */
        track_msg("[role change] follower -> leader");

        /*
         * Push stable past the follower phase's commits before stepping up; otherwise eviction
         * couldn't reconcile pages holding updates newer than stable, and those pages would stay
         * pinned in cache during step-up.
         */
        timestamp_sync_threads_commit_ts();
        timestamp_once(session, false, false);

        testutil_check(g.wts_conn->reconfigure(g.wts_conn, "disaggregated=(role=leader)"));
        testutil_check(session->checkpoint(session, NULL));

        /* Verify that this step-up checkpoint persisted the correct KEK. */
        disagg_key_validate_after_checkpoint(session);
    }
    wt_wrap_close_session(session);
    /* After every switch, verify the contents of each table */
    wts_verify_mirrors(g.wts_conn, NULL, NULL);
}
