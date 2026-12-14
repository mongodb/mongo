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

#include <malloc.h>

/*
 * Memory held by a scan of sparse index-like pages must stay near the cache size. Each leaf page
 * holds about one entry, so it is far smaller than the file block it was read from. If the read
 * buffers stay at the block size, the memory held is several times what the cache accounts for.
 *
 * The record count sets the size of the workload, and the cache size scales with it.
 */
#define RECORDS_PER_CACHE_MB 62500

#define KEEP_EVERY 13
#define KEY_SIZE 300
#define SAMPLE_INTERVAL 1000
#define TABLE_URI "table:cache_read_trim"

/*
 * allocated_bytes --
 *     Bytes currently allocated through malloc, including the allocator's per-block overhead and
 *     rounding.
 *
 * This is the memory handed out to callers and not yet freed. It excludes memory the allocator has
 *     reserved but not handed out and freed memory it keeps for reuse, so it is not the resident
 *     size of the process. Read buffers are allocated and written, so they are counted here and are
 *     resident.
 */
static size_t
allocated_bytes(void)
{
#ifdef HAVE_MALLINFO2
    struct mallinfo2 info;

    info = mallinfo2();
    return ((size_t)info.uordblks + (size_t)info.hblkhd);
#else
    struct mallinfo info;

    /* The fields are ints, which is enough for the sizes used here. */
    info = mallinfo();
    return ((size_t)(unsigned int)info.uordblks + (size_t)(unsigned int)info.hblkhd);
#endif
}

/*
 * allocated_growth --
 *     Bytes allocated since the baseline. This is signed because memory allocated before the
 *     baseline can be freed afterwards.
 */
static int64_t
allocated_growth(size_t baseline)
{
    return ((int64_t)allocated_bytes() - (int64_t)baseline);
}

/*
 * allocator_reports_usage --
 *     Whether the allocator accounts for small allocations, which it does not under a sanitizer.
 *
 * The probe allocates the way WiredTiger allocates a page read buffer. The block read path sizes a
 *     buffer with the buffer-init call, which grows it through the buffer-grow and realloc
 *     routines, so the allocation reaches the allocator as a realloc of a null pointer. The probe
 *     uses the same call, with blocks of the allocation size that the scan reads, and writes to
 *     each buffer as a read does.
 */
static bool
allocator_reports_usage(WT_SESSION_IMPL *session)
{
    WT_ITEM *bufs;
    size_t baseline, i, nbufs;
    int64_t grown;

    nbufs = (32 * WT_MEGABYTE) / (4 * WT_KILOBYTE);
    bufs = dcalloc(nbufs, sizeof(WT_ITEM));
    baseline = allocated_bytes();
    for (i = 0; i < nbufs; ++i) {
        testutil_check(__wt_buf_init(session, &bufs[i], 4 * WT_KILOBYTE));
        memset(bufs[i].mem, 0, bufs[i].memsize);
    }
    grown = allocated_growth(baseline);
    for (i = 0; i < nbufs; ++i)
        __wt_buf_free(session, &bufs[i]);
    free(bufs);

    return (grown >= (int64_t)(nbufs * 4 * WT_KILOBYTE / 10 * 9));
}

/*
 * make_key --
 *     Build a fixed size key.
 */
static void
make_key(char *key, uint64_t i)
{
    memset(key, 'x', KEY_SIZE);
    key[KEY_SIZE] = '\0';
    testutil_snprintf(key, KEY_SIZE + 1, "k%012" PRIu64, i);
    key[strlen(key)] = 'x';
}

/*
 * populate --
 *     Load the table, then leave about one entry in every leaf page.
 */
static void
populate(TEST_OPTS *opts, WT_SESSION *session)
{
    WT_CURSOR *cursor;
    uint64_t i;
    char key[KEY_SIZE + 1];

    testutil_check(session->create(session, TABLE_URI,
      "key_format=S,value_format=S,allocation_size=4KB,leaf_page_max=4KB,internal_page_max=4KB"));

    testutil_check(session->open_cursor(session, TABLE_URI, NULL, "bulk", &cursor));
    for (i = 0; i < opts->nrecords; ++i) {
        make_key(key, i);
        cursor->set_key(cursor, key);
        cursor->set_value(cursor, "");
        testutil_check(cursor->insert(cursor));
    }
    testutil_check(cursor->close(cursor));
    testutil_check(session->checkpoint(session, NULL));

    testutil_check(session->open_cursor(session, TABLE_URI, NULL, NULL, &cursor));
    for (i = 0; i < opts->nrecords; ++i) {
        if (i % KEEP_EVERY == 0)
            continue;
        make_key(key, i);
        cursor->set_key(cursor, key);
        testutil_check(cursor->remove(cursor));
    }
    testutil_check(cursor->close(cursor));
    testutil_check(session->checkpoint(session, NULL));
    testutil_check(session->checkpoint(session, NULL));
}

/*
 * get_stat --
 *     Read a connection statistic.
 */
static int64_t
get_stat(WT_SESSION *session, int stat)
{
    WT_CURSOR *cursor;
    int64_t value;

    testutil_check(session->open_cursor(session, "statistics:", NULL, NULL, &cursor));
    cursor->set_key(cursor, stat);
    testutil_check(cursor->search(cursor));
    testutil_check(cursor->get_value(cursor, NULL, NULL, &value));
    testutil_check(cursor->close(cursor));
    return (value);
}

/*
 * main --
 *     Scan a table of sparse pages with a cache much smaller than the data, and check that the
 *     memory the scan holds stays near the cache size.
 */
int
main(int argc, char *argv[])
{
    TEST_OPTS *opts, _opts;

    opts = &_opts;
    memset(opts, 0, sizeof(*opts));
    opts->nrecords = RECORDS_PER_CACHE_MB * 96;
    testutil_check(testutil_parse_opts(argc, argv, opts));
    testutil_recreate_dir(opts->home);

    WT_CURSOR *cursor;
    WT_SESSION *session;
    size_t baseline, cache_size;
    int64_t evicted, peak, trimmed;
    uint64_t count;
    char config[128];
    bool reports;

    /* Check the allocator with a connection that is closed before the workload starts. */
    testutil_check(wiredtiger_open(opts->home, NULL, "create", &opts->conn));
    testutil_check(opts->conn->open_session(opts->conn, NULL, NULL, &session));
    reports = allocator_reports_usage((WT_SESSION_IMPL *)session);
    testutil_check(opts->conn->close(opts->conn, NULL));
    opts->conn = NULL;
    if (!reports) {
        (void)printf("skipping: the allocator does not report allocated bytes\n");
        testutil_cleanup(opts);
        return (EXIT_SUCCESS);
    }
    testutil_recreate_dir(opts->home);

    cache_size = (opts->nrecords / RECORDS_PER_CACHE_MB) * WT_MEGABYTE;
    testutil_assert(cache_size > 0);

    testutil_check(wiredtiger_open(
      opts->home, NULL, "create,cache_size=64MB,mmap=false,statistics=(all)", &opts->conn));
    testutil_check(opts->conn->open_session(opts->conn, NULL, NULL, &session));
    populate(opts, session);
    testutil_check(opts->conn->close(opts->conn, NULL));

    /* Reopen so that every page is read from disk into a small cache. */
    testutil_snprintf(config, sizeof(config),
      "cache_size=%" WT_SIZET_FMT ",mmap=false,statistics=(all)", cache_size);
    testutil_check(wiredtiger_open(opts->home, NULL, config, &opts->conn));
    testutil_check(opts->conn->open_session(opts->conn, NULL, NULL, &session));

    baseline = allocated_bytes();
    peak = 0;
    count = 0;
    testutil_check(session->open_cursor(session, TABLE_URI, NULL, NULL, &cursor));
    while (cursor->next(cursor) == 0) {
        if (++count % SAMPLE_INTERVAL == 0)
            peak = WT_MAX(peak, allocated_growth(baseline));
    }
    testutil_check(cursor->close(cursor));
    peak = WT_MAX(peak, allocated_growth(baseline));
    testutil_assert(count == (opts->nrecords + KEEP_EVERY - 1) / KEEP_EVERY);

    trimmed = get_stat(session, WT_STAT_CONN_CACHE_READ_TRIMMED);
    evicted = get_stat(session, WT_STAT_CONN_CACHE_EVICTION_PAGES_SEEN);
    (void)printf("peak=%" PRId64 " cache_size=%" WT_SIZET_FMT " evicted=%" PRId64
                 " trimmed=%" PRId64 "\n",
      peak, cache_size, evicted, trimmed);

    /* Read buffers left at the block size would hold several times what the cache accounts for. */
    testutil_assertfmt(peak < (int64_t)(cache_size + cache_size / 2),
      "peak memory growth %" PRId64 " is not within 1.5x the cache size %" WT_SIZET_FMT, peak,
      cache_size);

    /* The pages must have been read and evicted, or the bound proves nothing. */
    testutil_assert(trimmed > 0);
    testutil_assert(evicted > 0);

    testutil_cleanup(opts);
    return (EXIT_SUCCESS);
}
