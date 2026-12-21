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

#include "math.h"
#include "test_util.h"

#ifdef HAVE_SETRLIMIT
#include <sys/resource.h>
#endif
#include <setjmp.h>
#include <signal.h>
#include <sys/socket.h>

#define BUILDDIR "../../"
#define EXTPATH BUILDDIR "ext/" /* Extensions path */
#ifndef EXT_LIBPATH
#define EXT_LIBPATH ".libs/"
#endif

/* Collators. */
#define REVERSE_PATH EXTPATH "collators/reverse/" EXT_LIBPATH "libwiredtiger_reverse_collator.so"

/* Compressors. */
#define LZ4_PATH EXTPATH "compressors/lz4/" EXT_LIBPATH "libwiredtiger_lz4.so"

#define SNAPPY_PATH EXTPATH "compressors/snappy/" EXT_LIBPATH "libwiredtiger_snappy.so"

#define ZLIB_PATH EXTPATH "compressors/zlib/" EXT_LIBPATH "libwiredtiger_zlib.so"

#define ZSTD_PATH EXTPATH "compressors/zstd/" EXT_LIBPATH "libwiredtiger_zstd.so"

/* Encryptors. */
#define ROTN_PATH EXTPATH "encryptors/rotn/" EXT_LIBPATH "libwiredtiger_rotn.so"

#define SODIUM_PATH EXTPATH "encryptors/sodium/" EXT_LIBPATH "libwiredtiger_sodium.so"

/*
 * To test the sodium encryptor, we use secretkey= rather than setting a keyid, because for a "real"
 * (vs. test-only) encryptor, keyids require some kind of key server, and (a) setting one up for
 * testing would be a nuisance and (b) currently the sodium encryptor doesn't support any anyway.
 *
 * It expects secretkey= to provide a hex-encoded 256-bit chacha20 key. This key will serve for
 * testing purposes.
 */
#define SODIUM_TESTKEY "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

#undef M
#define M(v) ((v) * WT_MILLION) /* Million */
#undef KILOBYTE
#define KILOBYTE(v) ((v) * WT_KILOBYTE)
#undef MEGABYTE
#define MEGABYTE(v) ((v) * WT_MEGABYTE)

/* Format isn't careful about path buffers, an easy to fix hard-coded length. */
#define MAX_FORMAT_PATH 1024

#define BACKUP_INFO_FILE "BACKUP_INFO"         /* Format's backup information for restart */
#define BACKUP_INFO_FILE_TMP "BACKUP_INFO.TMP" /* Format's backup information for restart */
#define BACKUP_MAX_COPY MEGABYTE(64)           /* Maximum size we'll read/write at a time */

#define FORMAT_OPERATION_REPS 3 /* 3 thread operations sets */

#define FOLLOWER_READ_ROWS 200  /* rows one follower snapshot read scans */
#define FOLLOWER_READ_PASSES 12 /* times it re-reads them */

#define FORMAT_PAD_BYTE '-'  /* modify pad byte */
#define MAX_MODIFY_ENTRIES 5 /* maximum change vectors */
#define REALLOC_MAX_TABLES 5 /* maximum number of tables with realloc_exact and realloc_malloc */
#define STR(s) #s
#define XSTR(s) STR(s)

/* Duration of the follower run in disagg switch mode. */
#define DISAGG_SWITCH_FOLLOWER_OPS_SEC 10

/* Post-drain window of continued leader writes (routed to ingest) before the write pause. */
#define DISAGG_STEPDOWN_INGEST_WINDOW_SEC 10

/* Number of RTS threads to use up to 10 (11 is for NULL config). */
#define RTS_THREADS_MAX 11

/* Session configuration to enable/disable prefetch. */
#define SESSION_PREFETCH_CFG_ON "prefetch=(enabled=true)"
#define SESSION_PREFETCH_CFG_OFF "prefetch=(enabled=false)"

#define MIN_TIMESTAMP 2 /* Minimum timestamp */

/* Capacity of the static push-mode key rotation history. */
#define KEY_PUSH_HISTORY_MAX 10 * WT_THOUSAND

#include "format_config.h"
extern CONFIG configuration_list[];

typedef struct {
    uint32_t v; /* integral value */
    char *vstr; /* string value */
    bool set;   /* value explicitly set */
} CONFIGV;

/*
 * The LANE data structure is used with predictable replay. With predictable replay, we want to make
 * sure that two threads can never act on the same key. The last bits of the timestamp to be used to
 * determine a lane, so it takes a while (LANE_COUNT operations) to cycle through the lanes. A lane
 * only acts on key numbers whose last bits match the lane. We also keep track of lanes via the
 * g.lanes array. This guarantees that a lane is only being used one at a time, which in turn
 * guarantees that a key can only be used once at a time.
 *
 * A more complete description of how this fits into predictable replay is in replay.c .
 */
typedef struct {
    wt_timestamp_t last_commit_ts;
    bool in_use;
} LANE;
#define LANE_NONE UINT32_MAX /* A lane number guaranteed to be illegal */
#define LANE_COUNT 1024u

/* Arguments to the read scanner. */
typedef struct {
    WT_CONNECTION *conn;
    WT_RAND_STATE *rnd;
} READ_SCAN_ARGS;

/*
 * Abstract lock that lets us use either pthread reader-writer locks or WiredTiger's own (likely
 * faster) implementation.
 */
typedef struct {
    union {
        WT_RWLOCK wt;
        pthread_rwlock_t pthread;
    } l;
    enum { LOCK_NONE = 0, LOCK_WT, LOCK_PTHREAD } lock_type;
} RWLOCK;

/* Arguments passed to the async step-down background thread. */
typedef struct {
    wt_thread_t *checkpoint_tid;
    wt_thread_t *timestamp_tid;
    volatile bool done; /* Set to true by the thread when step-down completes. */
} STEPDOWN_ARGS;

/* Session application private information referenced in the event handlers. */
typedef struct {
    WT_SESSION *trace; /* Tracing session for logging operations */
    const char *track; /* Tag for tracking operation progress */
} SAP;

/* AUTOMATIC FLAG VALUE GENERATION START 0 */
#define TIMESTAMP_OLDEST 0x1u
#define TIMESTAMP_STABLE 0x2u
/* AUTOMATIC FLAG VALUE GENERATION STOP 32 */

typedef enum { ROW, VAR } table_type;
typedef struct {
    u_int id;              /* table ID */
    char uri[32];          /* table URI */
    table_type type;       /* table type */
    char track_prefix[32]; /* table track message prefix */

    bool mirror;   /* Table is in a mirrored group */
    RWLOCK rwlock; /* Lock for shared/exclusive ops */

    uint32_t max_intl_page; /* page size configurations converted to bytes */
    uint32_t max_leaf_page;
    uint32_t max_mem_page;

    uint32_t rows_current; /* current row count */

    uint32_t key_rand_len[1031]; /* key: lengths */
    char *val_base;              /* value: base/original */
    uint32_t val_dup_data_len;   /* value: length of duplicate data items */

    CONFIGV v[V_ELEMENT_COUNT]; /* table configuration */
} TABLE;

/*
 * We read the configuration in a single pass, which means we don't know the table count until the
 * end, and it can be extended at any time. Start out with a single table, which contains all of the
 * global/default values, stored in the first slot of the tables array. If tables are added during
 * configuration, they are separately allocated, but we continue to use the first (base) table slot
 * for non-specific table or global configurations. In other words, the base information and the
 * only table's information are both in tables' slot 0 to start. If additional tables are
 * configured, the per-table information for each table is stored in tables slots 1-N. The number of
 * tables starts at 0, and if any tables are configured, it's incremented: in other words, if the
 * number of tables is 0, all of the information is in tables' slot 0. If the number of tables is
 * greater than 1, all of the base information is in tables slot 0, and tables slot 1 holds table
 * #1's specific information, slot #2 holds table #2's specific information and so on. This allows
 * general and table-specific information to be configured in any order, and as part of the final
 * table configuration, if there's more than a single table, the information in tables' slot 0 is
 * propagated out to the additional table slots.
 */
extern TABLE *tables[V_MAX_TABLES_CONFIG + 1]; /* Table array */
extern u_int ntables;

/*
 * Global and table-specific macros to retrieve configuration information. All of the tables contain
 * all of the possible configuration entries, but the first table slot contains all of the global
 * configuration information. The offset names a prefixed with "V_GLOBAL" and "V_TABLE" to reduce
 * the chance of a coding error retrieving the wrong configuration item. If returning string values,
 * convert NULL, where a configuration has never been set, to "off" for consistency.
 */
#define GV(off) (tables[0]->v[V_GLOBAL_##off].v)
#define GVS(off) \
    (tables[0]->v[V_GLOBAL_##off].vstr == NULL ? "off" : tables[0]->v[V_GLOBAL_##off].vstr)
#define NTV(table, off) ((table)->v[V_TABLE_##off].v)
#define NTVS(table, off) \
    ((table)->v[V_TABLE_##off].vstr == NULL ? "off" : (table)->v[V_TABLE_##off].vstr)
#define TV(off) NTV(table, off)
#define TVS(off) NTVS(table, off)
#define NT_EXPLICIT_SET(table, off) ((table)->v[V_TABLE_##off].set)
#define NT_EXPLICIT_OFF(table, off) (NT_EXPLICIT_SET(table, off) && !NTV(table, off))

#define DATASOURCE(table, ds) (strcmp((table)->v[V_TABLE_RUNS_SOURCE].vstr, ds) == 0)

typedef struct {
    wt_shared uint64_t leader_hash;
    wt_shared uint64_t follower_hash;
} DISAGG_MULTI_DB_HASH;

typedef struct {
    WT_CONNECTION *wts_conn;
    WT_CONNECTION *wts_conn_inmemory;

    bool backward_compatible;      /* Backward compatibility testing */
    bool configured;               /* Configuration completed */
    bool load_done;                /* Initial load completed */
    wt_shared bool expect_failure; /* We expect a failure */
    bool reopen;                   /* Reopen an existing database */
    bool workers_finished;         /* Operations completed */

    WT_CONNECTION *trace_conn; /* Tracing operations */
    WT_SESSION *trace_session;
    WT_SPINLOCK trace_lock;

#define TRACE 0x01u
#define TRACE_BULK 0x02u
#define TRACE_CURSOR 0x04u
#define TRACE_MIRROR_FAIL 0x08u
#define TRACE_READ 0x10u
#define TRACE_TIMESTAMP 0x20u
#define TRACE_TXN 0x40u
#define TRACE_ALL (TRACE_BULK | TRACE_CURSOR | TRACE_READ | TRACE_TIMESTAMP | TRACE_TXN)
    uint8_t trace_flags;

    int trace_retain;

    char home[FILENAME_MAX];          /* Home directory */
    char home_backup[FILENAME_MAX];   /* Backup file name */
    char home_config[FILENAME_MAX];   /* Run CONFIG file path */
    char home_key[FILENAME_MAX];      /* Key file filename */
    char home_page_log[FILENAME_MAX]; /* Page and log service home dir (disagg) */
    char home_stats[FILENAME_MAX];    /* Statistics file path */

    char *config_open; /* Command-line configuration */

    TABLE *base_mirror;    /* First mirrored table */
    bool mirror_col_store; /* Special case if mirroring column store table */

    bool background_compaction_running; /* Background compaction running */

    RWLOCK backup_lock; /* Backup running */
    uint64_t backup_id; /* Block incremental id */
    bool backup_incr;   /* Incremental backup */
    bool backup_verify; /* Verifying backup */

    WT_RAND_STATE data_rnd;  /* Global RNG state for data operations */
    WT_RAND_STATE extra_rnd; /* Global RNG state for extra operations */

    wt_timestamp_t timestamp;        /* Counter for timestamps */
    uint64_t prepared_id;            /* Counter for prepared id */
    wt_timestamp_t oldest_timestamp; /* Last timestamp used for oldest */
    wt_timestamp_t stable_timestamp; /* Last timestamp used for stable */

    uint64_t truncate_cnt; /* truncation operation counter */

    wt_timestamp_t replay_cached_committed; /* Our committed timestamp, cached */
    uint32_t replay_calculate_committed;    /* Times before recalculating cached committed */
    wt_timestamp_t reopen_timestamp;        /* Timestamp recovered when reopening the database */
    wt_timestamp_t replay_start_timestamp;  /* Timestamp at the beginning of a run */
    FILE *replay_op_log;                    /* Predictable replay per-run operation log */
    wt_timestamp_t stop_timestamp;          /* If non-zero, stop when stable reaches this */
    wt_timestamp_t timestamp_copy;          /* A copy of the timestamp, for safety checks */

    uint32_t operation_timeout_ms; /* Requested limit to complete operations in transaction */

    /*
     * Lock to freeze the timestamp counter during asynchronous step-down notification. Read lock:
     * held briefly in commit_transaction() while incrementing g.timestamp. Write lock: held
     * exclusively during notification to capture step_down_ts and advance g.timestamp past it,
     * ensuring all post-notify allocations land strictly above step_down_ts.
     */
    RWLOCK timestamp_lock;

    /*
     * Step-down state shared with the workers, protected by the mutex. A prepared transaction may
     * stay open while a step-down is in progress and resolve once the reconfiguration is done.
     */
    pthread_mutex_t stepdown_mutex;
    bool stepdown_in_progress;     /* Prepares may be held until the reconfiguration completes */
    bool stepdown_prepare_enabled; /* All workload tables support prepares spanning step-down */
    wt_timestamp_t stepdown_ts;    /* Step-down timestamp once set, else zero */
    u_int stepdown_held_count;     /* Prepares held so far during this step-down */

    /* Pause worker writes for the step-down reconfiguration. */
    volatile bool stepdown_pause_writes;

    volatile bool checkpoint_quit; /* Signal checkpoint thread to stop before workers finish. */
    volatile bool timestamp_quit;  /* Signal timestamp thread to stop before workers finish. */

    /*
     * Single-thread failure. Not a WiredTiger library lock because it's set up before configuring
     * anything.
     */
    pthread_rwlock_t death_lock;

    /* Any runs.type configuration. */
    char runs_type[64];

    /*
     * The minimum key size: A minimum key size of 13 is necessary, row-store keys have a leading
     * 10-digit number, and in the case of a row-store insert, a '.' and a two-character suffix.r
     * The 13 guarantees we never see a key we can't immediately convert to a numeric value without
     * modification (there's a trailing non-digit character after every key) and ensures inserts
     * never have a key that matches an original, bulk-loaded key.
     *
     * Range of common key prefix selection and the maximum table prefix length.
     */
#define KEY_LEN_CONFIG_MIN 13
#define PREFIX_LEN_CONFIG_MIN 15
#define PREFIX_LEN_CONFIG_MAX 80
    uint32_t prefix_len_max;

    volatile bool disagg_leader; /* If disaggregated storage role is configured as a leader. */
    pid_t follower_pid;          /* For multi-node disagg follower process */
    char checkpoint_metadata[FILENAME_MAX]; /* Last checkpoint metadata picked up by follower. */
    DISAGG_MULTI_DB_HASH *disagg_multi_db_hash; /* Leader and follower database hash */
    int disagg_multi_sync_socket;               /* Socket for leader-follower sync */

    /* Push-mode key rotation history, cleared on step-down; protected by key_push_lock. */
    pthread_rwlock_t key_push_lock;
    wt_timestamp_t key_push_history[KEY_PUSH_HISTORY_MAX]; /* Push-mode key rotation: timestamps */
    size_t key_push_count; /* Number of pushed timestamps recorded */

    bool column_store_config;           /* At least one column-store table configured */
    bool disagg_storage_config;         /* If disaggregated storage is configured */
    bool multi_table_config;            /* If configuring multiple tables */
    bool transaction_timestamps_config; /* If transaction timestamps configured on any table */

#define CHECKPOINT_OFF 1
#define CHECKPOINT_ON 2
#define CHECKPOINT_WIREDTIGER 3
    u_int checkpoint_config; /* Checkpoint configuration */

    LANE lanes[LANE_COUNT];     /* The lanes for multithreaded coordination  */
    pthread_rwlock_t lane_lock; /* Lock used when modifying lanes */
} GLOBAL;
extern GLOBAL g;

/* Timestamp to lane number */
#define LANE_NUMBER(ts) (ts & (LANE_COUNT - 1))

/* Worker thread operations. */
typedef enum { INSERT = 1, MODIFY, READ, REMOVE, TRUNCATE, UPDATE } thread_op;

/* Worker read operations. */
typedef enum { NEXT, PREV, SEARCH, SEARCH_NEAR } read_operation;

/* Operation snapshot. */
typedef struct {
    thread_op op;  /* Operation */
    uint64_t opid; /* Operation ID */

    u_int id;       /* Table ID */
    uint64_t keyno; /* Row number */

    wt_timestamp_t ts;         /* Timestamp at which to repeat the operation */
    wt_timestamp_t durable_ts; /* Durable timestamp of the written or observed version */
    bool repeatable;           /* Operation can be repeated */

    uint64_t last; /* Inclusive end of a truncate range */

    WT_ITEM key;   /* Generated key for row-store inserts */
    WT_ITEM value; /* If not a delete or truncate, the value. */
} SNAP_OPS;

typedef struct {
    SNAP_OPS *snap_state_current;
    SNAP_OPS *snap_state_end;
    SNAP_OPS *snap_state_first;
    SNAP_OPS *snap_state_list;
} SNAP_STATE;

typedef struct {
    int id;          /* thread ID */
    wt_thread_t tid; /* thread ID */

    SAP sap; /* Thread's session event handler information */

    WT_RAND_STATE data_rnd;  /* thread RNG state for data operations */
    WT_RAND_STATE extra_rnd; /* thread RNG state for extra operations */

    uint32_t lane;     /* Current lane for replay */
    thread_op op;      /* Operation */
    bool replay_again; /* Need to redo an operation at a timestamp. */

    volatile bool quit; /* thread should quit */

    /* Set when the write pause has been observed with no transaction in flight. */
    volatile bool pause_ack;

    uint64_t ops;    /* total operations */
    uint64_t commit; /* operation counts */
    uint64_t insert;
    uint64_t modify;
    uint64_t prepare;
    uint64_t remove;
    uint64_t rollback;
    uint64_t search;
    uint64_t truncate;
    uint64_t update;

    WT_SESSION *session; /* WiredTiger session */
    WT_CURSOR **cursors; /* WiredTiger cursors, maps one-to-one to tables */
    WT_CURSOR *cursor;   /* Current cursor */
    TABLE *table;        /* Current table */

    struct col_insert {
        uint32_t insert_list[256]; /* Inserted column-store records, maps one-to-one to tables */
        u_int insert_list_cnt;
    } *col_insert;

    uint64_t keyno;                 /* key */
    WT_ITEM *key, _key;             /* read key */
    WT_ITEM *value, _value;         /* read value */
    WT_ITEM *new_value, _new_value; /* insert, modify or update value */
    WT_ITEM mirror_value;           /* snapshot-isolation mirror read comparison */

    uint64_t last; /* truncate range */
    WT_ITEM *lastkey, _lastkey;

    bool ignore_prepare;       /* read with ignore_prepare */
    bool stepdown_held;        /* Prepare held across the step-down, protected by stepdown_mutex */
    bool txn_wrote;            /* Current transaction has written, protected by stepdown_mutex */
    bool repeatable_reads;     /* if read ops repeatable */
    bool repeatable_wrap;      /* if circular buffer wrapped */
    uint64_t opid;             /* Operation ID */
    wt_timestamp_t commit_ts;  /* commit timestamp */
    wt_timestamp_t durable_ts; /* last committed transaction's durable timestamp */
    wt_timestamp_t prepare_ts; /* prepare timestamp */
    wt_timestamp_t read_ts;    /* read timestamp */
    wt_timestamp_t replay_ts;  /* allocated timestamp for predictable replay */
    wt_timestamp_t stable_ts;  /* stable timestamp */
    SNAP_STATE snap_states[2];
    SNAP_STATE *s; /* points to one of the snap_states */

#define snap_current s->snap_state_current
#define snap_end s->snap_state_end
#define snap_first s->snap_state_first
#define snap_list s->snap_state_list

    int nentries; /* Modify operations */
    WT_MODIFY entries[MAX_MODIFY_ENTRIES];
    WT_ITEM moda, modb; /* Temporary buffers for modify checks */

    int op_ret;         /* Operation return. */
    bool op_bound_read; /* Operation was a read with cursor bounds applied. */

#define TINFO_RUNNING 1  /* Running */
#define TINFO_COMPLETE 2 /* Finished */
#define TINFO_JOINED 3   /* Resolved */
    volatile int state;  /* state */
} TINFO;
extern TINFO **tinfo_list;

WT_THREAD_RET alter(void *);
WT_THREAD_RET background_compact(void *);
WT_THREAD_RET backup(void *);
WT_THREAD_RET checkpoint(void *);
WT_THREAD_RET compact(void *);
WT_THREAD_RET follower(void *);
WT_THREAD_RET follower_read_no_ts(void *);
WT_THREAD_RET disagg_key_rotation(void *);
void disagg_key_push_initial(WT_CONNECTION *, bool);
void disagg_key_history_clear(void);
void disagg_key_validate_after_checkpoint(WT_SESSION *);
int follower_fetch_full_metadata(WT_SESSION *, WT_PAGE_LOG *, const WT_ITEM *, WT_ITEM *);
WT_THREAD_RET hs_cursor(void *);
WT_THREAD_RET import(void *);
WT_THREAD_RET random_kv(void *);
WT_THREAD_RET timestamp(void *);

uint32_t atou32(const char *, const char *, int);
uint64_t checksum_database(WT_SESSION *);
void abort_with_state_dump(WT_CONNECTION *, const char *) WT_GCC_FUNC_DECL_ATTRIBUTE((noreturn));
void config_clear(void);
void config_compat(const char **);
void config_error(void);
void config_file(const char *);
void config_print(bool);
void config_random_generators(void);
void config_run(void);
void config_single(TABLE *, const char *, bool);
void create_database(const char *home, WT_CONNECTION **connp);
void cursor_dump_page(WT_CURSOR *, const char *);
void disagg_async_stepdown(wt_thread_t *, wt_thread_t *);
bool disagg_stepdown_hold_prepared(TINFO *);
bool disagg_stepdown_resolution_paused(void);
WT_THREAD_RET disagg_stepdown_thread(void *);
bool disagg_is_mode_switch(void);
bool disagg_is_multi_node(void);
void disagg_setup_multi_node(void);
void disagg_switch_roles(void);
void disagg_teardown_multi_node(void);
void disagg_sync_multi_node(WT_SESSION *);
const char *session_prefetch_cfg(void);
void fclose_and_clear(FILE **);
void follower_read_latest_checkpoint(void);
void key_gen_common(TABLE *, WT_ITEM *, uint64_t, const char *);
void key_gen_init(WT_ITEM *);
void key_gen_teardown(WT_ITEM *);
void key_init(TABLE *, void *);
void lock_destroy(WT_SESSION *, RWLOCK *);
void lock_init(WT_SESSION *, RWLOCK *);
void locks_init(WT_CONNECTION *);
void operations(u_int, u_int, u_int);
void path_setup(const char *);
void set_alarm(u_int);
void set_core(bool);
void snap_init(TINFO *);
void snap_op_init(TINFO *, wt_timestamp_t, bool);
void snap_repeat_stable(WT_SESSION *, TINFO **, size_t, bool);
void snap_repeat_single(TINFO *);
wt_timestamp_t snap_repeat_ts_span(void);
int snap_repeat_txn(TINFO *);
void snap_repeat_update(TINFO *, bool);
void snap_teardown(TINFO *);
void snap_track(TINFO *, thread_op);
void table_dump_page(WT_SESSION *, const char *, TABLE *, uint64_t, const char *);
void table_verify(TABLE *, void *);
void timestamp_init(void);
wt_timestamp_t timestamp_minimum_committed(void);
wt_timestamp_t timestamp_minimum_committed_for_stepdown(void);
uint64_t next_timestamp(WT_SESSION *);
void timestamp_once(WT_SESSION *, bool, bool);
void timestamp_once_internal(WT_SESSION *, bool, bool, uint32_t);
void timestamp_sync_threads_commit_ts(void);
void replay_adjust_key(TINFO *, uint64_t);
wt_timestamp_t replay_commit_ts(TINFO *);
wt_timestamp_t replay_rollback_ts(TINFO *);
void replay_committed(TINFO *);
void replay_end_timed_run(void);
void replay_loop_begin(TINFO *, bool);
wt_timestamp_t replay_maximum_committed(void);
bool replay_operation_enabled(thread_op);
void replay_pause_after_rollback(TINFO *, uint32_t);
wt_timestamp_t replay_prepare_ts(TINFO *);
wt_timestamp_t replay_read_ts(TINFO *);
void replay_rollback(TINFO *);
void replay_run_begin(WT_SESSION *);
void replay_run_end(WT_SESSION *);
int timestamp_query(const char *, wt_timestamp_t *);
void timestamp_teardown(WT_SESSION *);
void trace_config(const char *);
void trace_init(void);
void trace_ops_init(TINFO *);
void trace_teardown(void);
void track(const char *, uint64_t);
void track_msg(const char *, ...) WT_GCC_FUNC_DECL_ATTRIBUTE((format(printf, 1, 2)));
void track_ops(TINFO *);
void val_gen(TABLE *, WT_RAND_STATE *, WT_ITEM *, uint64_t);
void val_gen_init(WT_ITEM *);
void val_gen_teardown(WT_ITEM *);
void val_init(TABLE *, void *);
void wt_wrap_open_session(
  WT_CONNECTION *conn, SAP *sap, const char *track, const char *cfg, WT_SESSION **sessionp);
void wt_wrap_close_session(WT_SESSION *session);
void wts_checkpoints(void);
void wts_close(WT_CONNECTION **);
void wts_create_database(void);
void wts_create_home(void);
void wts_dump(const char *, bool);
void wts_load(void);
void wts_load_done_stress(void);
void wts_open(const char *, WT_CONNECTION **, bool);
void wts_read_scan(TABLE *, void *);
void wts_reopen(void);
void wts_salvage(TABLE *, void *);
void wts_prepare_discover(WT_CONNECTION *);
void wts_stats(void);
void wts_verify(WT_CONNECTION *, bool);
void wts_verify_mirrored_truncate(TINFO *tinfo);
void wts_verify_mirrors(WT_CONNECTION *, const char *, TINFO *);

/* Backward compatibility to older versions of the WiredTiger library. */
#if !defined(CUR2S)
#define CUR2S(c) ((WT_SESSION_IMPL *)((WT_CURSOR *)c)->session)
#endif

#define WARN(fmt, ...) fprintf(stderr, "%s: WARNING: " fmt "\n", progname, __VA_ARGS__)

#include "format_inline.h"
