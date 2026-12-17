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
#include "test_util.h"
#include "wt_internal.h"

#include <errno.h>
#include <pthread.h>
#include <time.h>

#define TABLE_URI "table:page_wait"
#define NUM_RECORDS 16
#define NUM_PAGE_WAIT_ROUTES 7
#define VALUE_SIZE (3 * WT_KILOBYTE)
#define OWNER_WAIT_SECONDS 10

typedef struct {
    WT_CONNECTION *conn;
    uint64_t key;
    int ret;
} PAGE_OWNER_ARGS;

typedef enum {
    PAGE_WAIT_NEXT,
    PAGE_WAIT_PREV,
    PAGE_WAIT_SEARCH,
    PAGE_WAIT_SEARCH_NEAR,
    PAGE_WAIT_INSERT,
    PAGE_WAIT_UPDATE,
    PAGE_WAIT_REMOVE
} PAGE_WAIT_OPERATION;

typedef struct {
    const char *name;
    PAGE_WAIT_OPERATION operation;
    uint64_t position_key;
    uint64_t operation_key;
    bool position_cursor;
} PAGE_WAIT_ROUTE;

static pthread_mutex_t page_owner_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t page_owner_cond = PTHREAD_COND_INITIALIZER;
static bool pause_owner_compression = false;
static bool owner_compressing = false;
static bool page_wait_callback_called = false;
static WT_SESSION *target_session = NULL;

/*
 * pause_compress --
 *     Hold eviction in page reconciliation until the reader has tested the locked-page wait.
 */
static int
pause_compress(WT_COMPRESSOR *compressor, WT_SESSION *session, uint8_t *src, size_t src_len,
  uint8_t *dst, size_t dst_len, size_t *result_lenp, int *compression_failed)
{
    (void)compressor;
    (void)session;
    (void)src;
    (void)dst;
    (void)dst_len;

    *result_lenp = src_len;
    *compression_failed = 1;

    testutil_check(pthread_mutex_lock(&page_owner_mutex));
    if (pause_owner_compression) {
        owner_compressing = true;
        testutil_check(pthread_cond_broadcast(&page_owner_cond));
        while (pause_owner_compression)
            testutil_check(pthread_cond_wait(&page_owner_cond, &page_owner_mutex));
    }
    testutil_check(pthread_mutex_unlock(&page_owner_mutex));

    return (0);
}

/*
 * pause_decompress --
 *     Pass data through if WiredTiger requests decompression.
 */
static int
pause_decompress(WT_COMPRESSOR *compressor, WT_SESSION *session, uint8_t *src, size_t src_len,
  uint8_t *dst, size_t dst_len, size_t *result_lenp)
{
    (void)compressor;
    (void)session;

    if (dst_len < src_len)
        return (EINVAL);
    memcpy(dst, src, src_len);
    *result_lenp = src_len;
    return (0);
}

static WT_COMPRESSOR page_wait_compressor = {pause_compress, pause_decompress, NULL, NULL};

/*
 * handle_general --
 *     Abort a user session when it waits for a page held by eviction.
 */
static int
handle_general(WT_EVENT_HANDLER *handler, WT_CONNECTION *conn, WT_SESSION *session,
  WT_EVENT_TYPE type, void *arg)
{
    (void)handler;
    (void)conn;
    (void)arg;

    if (type != WT_EVENT_INTERRUPT_EVICTION)
        return (0);

    /* The target session bypasses cache assistance, so this is its eviction page-wait callback. */
    testutil_assert(session == target_session);
    page_wait_callback_called = true;
    /* Ask the waiting cursor operation to abort with WT_ROLLBACK. */
    return (-1);
}

static WT_EVENT_HANDLER event_handler = {NULL, NULL, NULL, NULL, handle_general};

/*
 * get_stat --
 *     Return a connection statistic.
 */
static int64_t
get_stat(WT_SESSION *session, int key)
{
    WT_CURSOR *stat_cursor;
    int64_t value;
    const char *description, *value_string;

    testutil_check(session->open_cursor(session, "statistics:", NULL, NULL, &stat_cursor));
    stat_cursor->set_key(stat_cursor, key);
    testutil_check(stat_cursor->search(stat_cursor));
    testutil_check(stat_cursor->get_value(stat_cursor, &description, &value_string, &value));
    testutil_check(stat_cursor->close(stat_cursor));
    return (value);
}

/*
 * create_data --
 *     Create the table and populate it with enough pages to evict.
 */
static void
create_data(WT_SESSION *session)
{
    WT_CURSOR *cursor;
    uint64_t i;
    char value[VALUE_SIZE + 1];

    testutil_check(session->create(session, TABLE_URI,
      "key_format=Q,value_format=S,allocation_size=512B,leaf_page_max=4KB,"
      "leaf_value_max=4KB,split_pct=50,block_compressor=page_wait"));

    /* Keep values inline and split early so adjacent keys occupy separate leaf pages. */
    memset(value, 'v', VALUE_SIZE);
    value[VALUE_SIZE] = '\0';
    testutil_check(session->open_cursor(session, TABLE_URI, NULL, NULL, &cursor));
    for (i = 0; i < NUM_RECORDS; ++i) {
        cursor->set_key(cursor, i);
        cursor->set_value(cursor, value);
        testutil_check(cursor->insert(cursor));
    }
    testutil_check(cursor->close(cursor));
}

/*
 * put_data_on_disk --
 *     Checkpoint the populated table and evict its pages so subsequent reads can race with
 *     eviction.
 */
static void
put_data_on_disk(WT_SESSION *session)
{
    WT_CURSOR *cursor;
    uint64_t i;

    testutil_check(session->checkpoint(session, NULL));

    /* The debug cursor evicts the page it is positioned on when reset. */
    testutil_check(
      session->open_cursor(session, TABLE_URI, NULL, "debug=(release_evict)", &cursor));
    for (i = 0; i < NUM_RECORDS; ++i) {
        cursor->set_key(cursor, i);
        testutil_check(cursor->search(cursor));
        testutil_check(cursor->reset(cursor));
    }
    testutil_check(cursor->close(cursor));
}

/*
 * find_adjacent_leaf_keys --
 *     Find three consecutive keys that reside on different leaf pages.
 */
static bool
find_adjacent_leaf_keys(
  WT_SESSION *session, uint64_t *previous_keyp, uint64_t *target_keyp, uint64_t *next_keyp)
{
    WT_CURSOR *cursor;
    WT_CURSOR_BTREE *cbt;
    WT_REF *middle_ref, *previous_ref;
    uint64_t key, previous_key;
    bool found_middle;

    testutil_check(session->open_cursor(session, TABLE_URI, NULL, NULL, &cursor));
    cbt = (WT_CURSOR_BTREE *)cursor;

    previous_key = 0;
    found_middle = false;
    cursor->set_key(cursor, previous_key);
    testutil_check(cursor->search(cursor));
    previous_ref = cbt->ref;
    middle_ref = NULL;

    for (key = 1; key < NUM_RECORDS; ++key) {
        cursor->set_key(cursor, key);
        testutil_check(cursor->search(cursor));
        if (!found_middle && cbt->ref != previous_ref) {
            *previous_keyp = previous_key;
            *target_keyp = key;
            middle_ref = cbt->ref;
            found_middle = true;
        } else if (found_middle && cbt->ref != middle_ref) {
            *next_keyp = key;
            testutil_check(cursor->close(cursor));
            return (true);
        }
        previous_key = key;
        previous_ref = cbt->ref;
    }

    testutil_check(cursor->close(cursor));
    return (false);
}

/*
 * wait_for_page_owner --
 *     Wait until eviction is paused while compressing the page that the reader will request.
 */
static bool
wait_for_page_owner(void)
{
    struct timespec deadline;
    int ret;
    bool waiting;

    testutil_check(clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += OWNER_WAIT_SECONDS;

    testutil_check(pthread_mutex_lock(&page_owner_mutex));
    ret = 0;
    while (!owner_compressing && ret == 0)
        ret = pthread_cond_timedwait(&page_owner_cond, &page_owner_mutex, &deadline);
    waiting = owner_compressing;
    testutil_check(pthread_mutex_unlock(&page_owner_mutex));

    testutil_assert(ret == 0 || ret == ETIMEDOUT);
    return (waiting);
}

/*
 * release_page_owner --
 *     Allow eviction to finish its reconciliation and release the page.
 */
static void
release_page_owner(void)
{
    testutil_check(pthread_mutex_lock(&page_owner_mutex));
    pause_owner_compression = false;
    testutil_check(pthread_cond_broadcast(&page_owner_cond));
    testutil_check(pthread_mutex_unlock(&page_owner_mutex));
}

/*
 * evict_target_page --
 *     Update and evict a page, then pause in reconciliation until the reader routes finish.
 */
static WT_THREAD_RET
evict_target_page(void *arg)
{
    PAGE_OWNER_ARGS *args;
    WT_CURSOR *cursor;
    WT_SESSION *session;
    char value[VALUE_SIZE + 1];

    args = (PAGE_OWNER_ARGS *)arg;
    testutil_check(args->conn->open_session(args->conn, NULL, NULL, &session));

    memset(value, 'w', VALUE_SIZE);
    value[VALUE_SIZE] = '\0';
    testutil_check(session->open_cursor(session, TABLE_URI, NULL, NULL, &cursor));
    testutil_check(session->begin_transaction(session, NULL));
    cursor->set_key(cursor, args->key);
    cursor->set_value(cursor, value);
    testutil_check(cursor->update(cursor));
    testutil_check(session->commit_transaction(session, NULL));
    testutil_check(cursor->close(cursor));

    testutil_check(
      session->open_cursor(session, TABLE_URI, NULL, "debug=(release_evict)", &cursor));
    cursor->set_key(cursor, args->key);
    testutil_check(cursor->search(cursor));
    testutil_check(cursor->reset(cursor));
    testutil_check(cursor->close(cursor));
    testutil_check(session->close(session, NULL));
    args->ret = 0;

    return (WT_THREAD_RET_VALUE);
}

/*
 * execute_page_wait_operation --
 *     Run one cursor operation that must access the page held by eviction.
 */
static int
execute_page_wait_operation(WT_CURSOR *cursor, PAGE_WAIT_ROUTE *route)
{
    int exact;
    char value[VALUE_SIZE + 1];

    switch (route->operation) {
    case PAGE_WAIT_NEXT:
        return (cursor->next(cursor));
    case PAGE_WAIT_PREV:
        return (cursor->prev(cursor));
    case PAGE_WAIT_SEARCH:
        cursor->set_key(cursor, route->operation_key);
        return (cursor->search(cursor));
    case PAGE_WAIT_SEARCH_NEAR:
        cursor->set_key(cursor, route->operation_key);
        return (cursor->search_near(cursor, &exact));
    case PAGE_WAIT_INSERT:
    case PAGE_WAIT_UPDATE:
        memset(value, 'r', VALUE_SIZE);
        value[VALUE_SIZE] = '\0';
        cursor->set_key(cursor, route->operation_key);
        cursor->set_value(cursor, value);
        return (
          route->operation == PAGE_WAIT_INSERT ? cursor->insert(cursor) : cursor->update(cursor));
    case PAGE_WAIT_REMOVE:
        cursor->set_key(cursor, route->operation_key);
        return (cursor->remove(cursor));
    }

    testutil_assertfmt(false, "Unknown page wait operation: %d", route->operation);
    return (WT_ERROR);
}

/*
 * run_page_wait_operation --
 *     Run one cursor operation while the eviction owner holds its target page.
 */
static int
run_page_wait_operation(WT_CONNECTION *conn, PAGE_WAIT_ROUTE *route, bool *callback_calledp)
{
    WT_CURSOR *cursor;
    WT_SESSION *session;
    int ret;

    testutil_check(conn->open_session(conn, &event_handler, "ignore_cache_size=true", &session));
    target_session = session;
    testutil_check(session->begin_transaction(session, "isolation=read-uncommitted"));
    testutil_check(session->open_cursor(session, TABLE_URI, NULL, NULL, &cursor));
    if (route->position_cursor) {
        cursor->set_key(cursor, route->position_key);
        testutil_check(cursor->search(cursor));
    }

    page_wait_callback_called = false;
    ret = execute_page_wait_operation(cursor, route);
    *callback_calledp = page_wait_callback_called;
    testutil_check(session->rollback_transaction(session, NULL));
    testutil_check(cursor->close(cursor));
    testutil_check(session->close(session, NULL));
    target_session = NULL;
    return (ret);
}

/*
 * main --
 *     Verify cursor operations return WT_ROLLBACK when they wait for an eviction-locked page.
 */
int
main(int argc, char *argv[])
{
    TEST_OPTS *opts, _opts;
    WT_CONNECTION *conn;
    WT_SESSION *session;
    WT_SESSION *stat_session;
    PAGE_OWNER_ARGS owner_args;
    PAGE_WAIT_ROUTE routes[NUM_PAGE_WAIT_ROUTES];
    char home[1024];
    uint64_t previous_key, target_key, next_key;
    int64_t eviction_page_locked_interrupted_before, eviction_page_locked_interrupted_after;
    bool callback_called, owner_is_paused;
    int ret;
    size_t i;
    pthread_t page_owner;

    opts = &_opts;
    memset(opts, 0, sizeof(*opts));
    testutil_check(testutil_parse_opts(argc, argv, opts));
    testutil_work_dir_from_path(home, sizeof(home), "WT_TEST.page-wait-rollback");
    testutil_recreate_dir(home);

    testutil_check(wiredtiger_open(home, NULL,
      "create,cache_size=1MB,eviction=(threads_min=1,threads_max=1),statistics=(all)", &conn));
    testutil_check(conn->add_compressor(conn, "page_wait", &page_wait_compressor, NULL));

    testutil_check(conn->open_session(conn, NULL, NULL, &session));
    create_data(session);
    put_data_on_disk(session);
    testutil_assert(find_adjacent_leaf_keys(session, &previous_key, &target_key, &next_key));
    testutil_check(session->close(session, NULL));

    routes[0] = (PAGE_WAIT_ROUTE){"next", PAGE_WAIT_NEXT, previous_key, 0, true};
    routes[1] = (PAGE_WAIT_ROUTE){"prev", PAGE_WAIT_PREV, next_key, 0, true};
    routes[2] = (PAGE_WAIT_ROUTE){"search", PAGE_WAIT_SEARCH, 0, target_key, false};
    routes[3] = (PAGE_WAIT_ROUTE){"search_near", PAGE_WAIT_SEARCH_NEAR, 0, target_key, false};
    routes[4] = (PAGE_WAIT_ROUTE){"insert", PAGE_WAIT_INSERT, 0, target_key, false};
    routes[5] = (PAGE_WAIT_ROUTE){"update", PAGE_WAIT_UPDATE, 0, target_key, false};
    routes[6] = (PAGE_WAIT_ROUTE){"remove", PAGE_WAIT_REMOVE, 0, target_key, false};

    testutil_check(pthread_mutex_lock(&page_owner_mutex));
    pause_owner_compression = true;
    owner_compressing = false;
    testutil_check(pthread_mutex_unlock(&page_owner_mutex));

    owner_args.conn = conn;
    owner_args.key = target_key;
    owner_args.ret = WT_ERROR;
    testutil_check(pthread_create(&page_owner, NULL, evict_target_page, &owner_args));

    owner_is_paused = wait_for_page_owner();
    testutil_assert(owner_is_paused);
    testutil_check(conn->open_session(conn, NULL, NULL, &stat_session));
    eviction_page_locked_interrupted_before =
      get_stat(stat_session, WT_STAT_CONN_EVICTION_PAGE_LOCKED_INTERRUPTED);
    testutil_check(stat_session->close(stat_session, NULL));

    for (i = 0; i < NUM_PAGE_WAIT_ROUTES; ++i) {
        printf("Testing cursor %s against an eviction-locked page\n", routes[i].name);
        ret = run_page_wait_operation(conn, &routes[i], &callback_called);
        testutil_assertfmt(
          callback_called, "%s: page wait callback was not called", routes[i].name);
        testutil_assertfmt(
          ret == WT_ROLLBACK, "%s: expected WT_ROLLBACK, got %d", routes[i].name, ret);
        testutil_check(pthread_mutex_lock(&page_owner_mutex));
        owner_is_paused = owner_compressing && pause_owner_compression;
        testutil_check(pthread_mutex_unlock(&page_owner_mutex));
        testutil_assertfmt(
          owner_is_paused, "%s: page owner finished before route completed", routes[i].name);
    }

    testutil_check(conn->open_session(conn, NULL, NULL, &stat_session));
    eviction_page_locked_interrupted_after =
      get_stat(stat_session, WT_STAT_CONN_EVICTION_PAGE_LOCKED_INTERRUPTED);
    testutil_check(stat_session->close(stat_session, NULL));
    testutil_assert(
      eviction_page_locked_interrupted_after - eviction_page_locked_interrupted_before ==
      NUM_PAGE_WAIT_ROUTES);

    release_page_owner();
    testutil_check(pthread_join(page_owner, NULL));
    testutil_assert(owner_args.ret == 0);

    testutil_check(conn->close(conn, NULL));
    testutil_cleanup(opts);
    return (EXIT_SUCCESS);
}
