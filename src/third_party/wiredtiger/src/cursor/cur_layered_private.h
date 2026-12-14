/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#pragma once

/*
 * WTI_CLAYERED_ROLE --
 *	The leader/follower role resolved for a layered-table operation.
 */
typedef enum { WTI_CLAYERED_ROLE_FOLLOWER, WTI_CLAYERED_ROLE_LEADER } WTI_CLAYERED_ROLE;

/*
 * WTI_CLAYERED_WRITE_TARGET --
 *	The constituent or constituents receiving a layered-table write.
 */
typedef enum {
    WTI_CLAYERED_WRITE_NONE,
    WTI_CLAYERED_WRITE_STABLE,
    WTI_CLAYERED_WRITE_INGEST,
    WTI_CLAYERED_WRITE_BOTH
} WTI_CLAYERED_WRITE_TARGET;

/*
 * WTI_CURSOR_LAYERED --
 *	A layered table cursor.
 */
struct __wti_cursor_layered {
    WT_CURSOR iface;

    WT_DATA_HANDLE *dhandle;

    WT_CURSOR *current_cursor; /* The current cursor for iteration */
    WT_CURSOR *ingest_cursor;  /* The ingest table */
    WT_CURSOR *stable_cursor;  /* The stable table */

    uint64_t next_random_seed;
    u_int next_random_sample_size;
    uint32_t txn_mod_count;              /* Transaction modification count after last access */
    uint64_t snapshot_builds;            /* Snapshots built by the session on last access */
    uint64_t read_timestamp;             /* Read timestamp on last access */
    uint64_t stable_checkpoint_meta_lsn; /* Checkpoint LSN stable cursor is on */
    WTI_CLAYERED_ROLE last_role;         /* Last-observed leader/follower role (change-detection) */
    uint64_t last_role_gen;              /* Role-change generation on last access */
    WT_ITEM prepare_blocked_key;         /* Prepare-blocked stable key saved across reopening */
    bool prepare_blocked_next;           /* Saved key was blocked by next, not prev */

/* AUTOMATIC FLAG VALUE GENERATION START 0 */
#define WTI_CLAYERED_ACTIVE 0x001u                   /* Incremented the session count */
#define WTI_CLAYERED_ITERATE_ALT_BLOCKED_NEXT 0x002u /* Forward alternate blocked */
#define WTI_CLAYERED_ITERATE_ALT_BLOCKED_PREV 0x004u /* Backward alternate blocked */
#define WTI_CLAYERED_ITERATE_NEXT 0x008u             /* Forward iteration */
#define WTI_CLAYERED_ITERATE_PREV 0x010u             /* Backward iteration */
#define WTI_CLAYERED_PREFETCH_DISABLED 0x020u        /* Pre-fetch disabled on the stable cursor */
#define WTI_CLAYERED_PREFETCH_ENABLED 0x040u         /* Pre-fetch enabled on the stable cursor */
#define WTI_CLAYERED_RANDOM 0x080u                   /* Random cursor operations only */
#define WTI_CLAYERED_SIZE_STAT 0x100u /* Accumulate the size summary on the active btree */
                                      /* AUTOMATIC FLAG VALUE GENERATION STOP 32 */
    uint32_t flags;
};

/*
 * WTI_CLAYERED_OP_MODE --
 *	The kind of layered-table operation.
 */
typedef enum {
    WTI_CLAYERED_MODE_SEARCH_NEAR, /* search_near */
    WTI_CLAYERED_MODE_SEARCH,      /* search */
    WTI_CLAYERED_MODE_ITERATE,     /* next, prev */
    WTI_CLAYERED_MODE_RANDOM,      /* next_random */
    WTI_CLAYERED_MODE_LARGEST_KEY, /* largest_key */
    WTI_CLAYERED_MODE_REMOVE,      /* remove */
    WTI_CLAYERED_MODE_WRITE        /* reserve, modify, insert, update */
} WTI_CLAYERED_OP_MODE;

#define WTI_CLAYERED_MODE_IS_WRITE(mode) \
    ((mode) == WTI_CLAYERED_MODE_REMOVE || (mode) == WTI_CLAYERED_MODE_WRITE)

/*
 * WTI_CLAYERED_OP --
 *	State gathered once for a single layered table cursor operation.
 */
struct __wti_clayered_op {
    WTI_CURSOR_LAYERED *clayered;    /* back-pointer; session via CUR2S(clayered) */
    WT_CURSOR *ingest;               /* resolved slot == clayered->ingest_cursor (may be NULL) */
    WT_CURSOR *stable;               /* resolved slot == clayered->stable_cursor (may be NULL) */
    WT_TRUNCATE_LIST *truncate_list; /* the layered table's truncate list */
    WT_COLLATOR *collator;
    uint64_t ignored_prepare_count; /* Transaction skip count at operation start */
    WTI_CLAYERED_WRITE_TARGET write_target;
    bool follower_blind_remove;
    bool ingest_refreshed; /* Ingest positioned or stepped in this merge pass */
    bool stable_refreshed; /* Stable positioned or stepped in this merge pass */
};
