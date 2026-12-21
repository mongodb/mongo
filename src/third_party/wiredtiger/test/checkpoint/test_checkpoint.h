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

#pragma once

#include "test_util.h"

#include <signal.h>

#define URI_BASE "table:__wt" /* File name */

#define ERR_KEY_MISMATCH 0x200001
#define ERR_DATA_MISMATCH 0x200002

/*
 * There are two different table types in the test, and a 'special' type of mixed (i.e a mixture of
 * the other two types.
 */
#define MAX_TABLE_TYPE 2
typedef enum { MIX = 0, ROW, COL } table_type; /* File type */

/* The number of timestamp slots in a worker's prepare window. */
#define PREPARE_TIMESTAMP_WINDOW 10

/*
 * Each worker iteration in predictable replay gets a disjoint timestamp range. The first timestamp
 * starts the window for sampling prepare, commit, durable and rollback timestamps.
 */
#define TIMESTAMPS_PER_ITERATION (g.prepare ? PREPARE_TIMESTAMP_WINDOW + 2 : 3)
#define RESERVED_TIMESTAMPS_FOR_ITERATION(threadcount, td, iter) \
    (((iter) * (uint64_t)(threadcount) + (uint64_t)((td)->info)) * TIMESTAMPS_PER_ITERATION + 1)

#define PRED_REPLAY_STABLE_PERIOD 100

/*
 * Per-table cookie structure.
 */
typedef struct {
    int id;
    table_type type; /* Type for table. */
    char uri[128];
} COOKIE;

typedef struct {
    int info;
    u_int start_key;
    u_int key_range;
    uint64_t ts; /* Only used for runs with predictable replay. */
    WT_RAND_STATE data_rnd;
    WT_RAND_STATE extra_rnd;
} THREAD_DATA;

typedef struct {
    TEST_OPTS opts;              /* Shared test options */
    char *home;                  /* Home directory */
    const char *checkpoint_name; /* Checkpoint name */
    WT_CONNECTION *conn;         /* WiredTiger connection */
    bool debug_mode;             /* History store stress test */
    u_int nkeys;                 /* Keys to load */
    u_int nops;                  /* Operations per thread */
    FILE *logfp;                 /* Message log file. */
    int ntables;                 /* Number tables configured */
    int ntables_created;         /* Number tables opened */
    int nworkers;                /* Number workers configured */
    int status;                  /* Exit status */

    bool checkpoint_slow_timing_stress;              /* Checkpoint slow timing stress */
    bool disagg_stable_dhandle_delay_timing_stress;  /* Disagg stable dhandle delay timing stress */
    bool evict_reposition_timing_stress;             /* Reposition the cursor for read operations */
    bool hs_checkpoint_timing_stress;                /* History store checkpoint timing stress */
    bool precise_checkpoint;                         /* Use precise checkpoint */
    bool prepare_checkpoint_delay_timing_stress;     /* Checkpoint prepare delay timing stress */
    bool transaction_id_release_delay_timing_stress; /* Snapshot release delay timing stress */
    bool sweep_stress;                               /* Sweep stress test */

    uint64_t ts_oldest;                   /* Current oldest timestamp */
    uint64_t ts_stable;                   /* Current stable timestamp */
    uint64_t prepared_id;                 /* Current prepared id */
    bool failpoint_eviction_split;        /* Fail point for eviction split. */
    bool failpoint_hs_delete_key_from_ts; /* Failpoint for hs key deletion. */
    bool failpoint_rec_before_wrapup;     /* Failpoint for reconciliation before wrapup */
    bool no_ts_deletes;                   /* Run with deletes without timestamps */
    bool prepare;                         /* Use prepare transactions */
    bool race_timestamps;                 /* Async update to oldest timestamp */

    bool use_timestamps;     /* Use txn timestamps. Start clock thread */
    bool predictable_replay; /* Run such that a predictable replay is possible. */
    wt_timestamp_t
      stop_ts; /* Run a replay until the stable timestamp reaches this stop timestamp. */

    COOKIE *cookies;               /* Per-table info */
    THREAD_DATA *td;               /* Per-thread info */
    WT_RWLOCK clock_lock;          /* Clock synchronization */
    wt_thread_t checkpoint_thread; /* Checkpoint thread */
    wt_thread_t clock_thread;      /* Clock thread */
} GLOBAL;
extern GLOBAL g;

#define log_print_err(m, e, fatal) log_print_err_worker(__func__, __LINE__, m, e, fatal)

#define WARN(fmt, ...) fprintf(stderr, "%s: WARNING: " fmt "\n", progname, __VA_ARGS__)

void end_threads(void);
int log_print_err_worker(const char *, int, const char *, int, int);
void start_threads(void);
int start_workers(void);
const char *type_to_string(table_type);
int verify_consistency(WT_SESSION *, wt_timestamp_t, bool);
void prepare_discover(WT_CONNECTION *conn, THREAD_DATA *td);
