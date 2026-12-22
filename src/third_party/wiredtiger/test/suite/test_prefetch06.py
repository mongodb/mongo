#!/usr/bin/env python
#
# Public Domain 2014-present MongoDB, Inc.
# Public Domain 2008-2014 WiredTiger, Inc.
#
# This is free and unencumbered software released into the public domain.
#
# Anyone is free to copy, modify, publish, use, compile, sell, or
# distribute this software, either in source code form or as a compiled
# binary, for any purpose, commercial or non-commercial, and by any
# means.
#
# In jurisdictions that recognize copyright laws, the author or authors
# of this software dedicate any and all copyright interest in the
# software to the public domain. We make this dedication for the benefit
# of the public at large and to the detriment of our heirs and
# successors. We intend this dedication to be an overt act of
# relinquishment in perpetuity of all present and future rights to this
# software under copyright law.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
# EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
# IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR
# OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
# ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
# OTHER DEALINGS IN THE SOFTWARE.

import time
import wiredtiger, wttest
from wtthread import Thread

# Pre-fetch must queue the leaf pages that follow the cursor, in the direction it is moving.
#
# Coverage is measured with statistics: a leaf page that pre-fetch already read into the cache
# costs the scanning session no disk read, so the share of the table's bytes that the scanning
# session had to read itself is the share pre-fetch did not reach before the scan did. The
# connection's own read total is the denominator, since every page is read from disk exactly once.

class test_prefetch06(wttest.WiredTigerTestCase):
    test_name = __qualname__
    uri = f'file:{test_name}'
    nrows = 100000
    # Loose coverage bound: coverage depends on the pre-fetch server winning its race, so the
    # bounds here only catch a scan that pre-fetch is barely helping at all.
    min_coverage = 0.6
    # Position a cursor here to start a scan mid-table.
    start_key = int(nrows * 0.9)
    # Yield the CPU periodically so the pre-fetch server is never starved.
    pace_rows = 50
    pace_sleep = 0.0005

    # Small leaf pages give a tree with around a hundred leaf pages per parent, so the parent's
    # first child is far from where a mid-table cursor starts.
    conn_config = ('statistics=(all),cache_size=1GB,'
                   'prefetch=(available=true,default=false)')
    create_config = 'allocation_size=512,leaf_page_max=512,key_format=i,value_format=i'
    enabled = 'prefetch=(enabled=true)'

    def setUp(self):
        super().setUp()
        self.session.create(self.uri, self.create_config)
        c = self.session.open_cursor(self.uri)
        self.session.begin_transaction()
        for i in range(1, self.nrows + 1):
            c[i] = i
        self.session.commit_transaction()
        c.close()
        self.session.checkpoint()

    def conn_stat(self, stat):
        s = self.conn.open_session()
        c = s.open_cursor('statistics:')
        value = c[stat][2]
        c.close()
        s.close()
        return value

    # The pre-fetch server drains its queue in the background, so a read can complete after the
    # scan that wanted it has moved on. Waiting for reads to stop progressing makes the
    # connection's read total a measure of which pages were queued, however slow the server is.
    # A queued page is not always read: the server skips refs that stop qualifying by the time
    # they are dequeued, without counting a read, so the counts never have to meet.
    drain_poll_secs = 0.1
    # Seconds without a completed pre-fetch read after which the queue is as drained as it
    # will get: long against scheduling hiccups, short against the drain timeout.
    drain_quiet_secs = 5.0

    def wait_prefetch_drain(self, timeout=60):
        deadline = time.time() + timeout
        last_read = 0
        quiet_secs = 0.0
        while time.time() < deadline:
            read = self.conn_stat(wiredtiger.stat.conn.prefetch_pages_read)
            if read == last_read:
                quiet_secs += self.drain_poll_secs
                if quiet_secs >= self.drain_quiet_secs:
                    return
            else:
                quiet_secs = 0.0
                last_read = read
            time.sleep(self.drain_poll_secs)
        self.fail(f'pre-fetch queue did not drain in {timeout}s: {last_read} pages read')

    def session_stat(self, session, stat):
        c = session.open_cursor('statistics:session')
        value = c[stat][2]
        c.close()
        return value

    # Reopen for a cold cache, then scan, returning the bytes the scanning session read from disk
    # itself and the connection's total. Every scan gets its own connection so the cache is empty
    # and the statistics start from zero.
    def scan(self, backward=False, start_key=None, prefetch=True):
        self.reopen_conn('.', self.conn_config)
        session = self.conn.open_session(self.enabled if prefetch else '')
        c = session.open_cursor(self.uri)
        if start_key is not None:
            c.set_key(start_key)
            c.search()
        step = c.prev if backward else c.next
        # Pace the scan: yielding the CPU lets the pre-fetch server keep up even on a starved
        # machine, so coverage measures which pages get queued, not how fast the server drains
        # its queue. A leaf holds ~50 rows.
        n = 0
        while step() == 0:
            n += 1
            if n % self.pace_rows == 0:
                time.sleep(self.pace_sleep)
        scan_bytes = self.session_stat(session, wiredtiger.stat.session.bytes_read)
        conn_bytes = self.conn_stat(wiredtiger.stat.conn.cache_bytes_read)
        c.close()
        session.close()
        return scan_bytes, conn_bytes

    # Four threads, each with its own session and its own quarter of the key space.
    def parallel_scan(self, backward=False):
        self.reopen_conn('.', self.conn_config)
        results: list[int | None] = [None] * 4

        def worker(k):
            lo, hi = k * self.nrows // 4, (k + 1) * self.nrows // 4
            session = self.conn.open_session(self.enabled)
            c = session.open_cursor(self.uri)
            c.set_key(hi if backward else lo + 1)
            c.search()
            step = c.prev if backward else c.next
            n = 0
            while step() == 0:
                key = c.get_key()
                if key < lo or key > hi:
                    break
                n += 1
                if n % self.pace_rows == 0:
                    time.sleep(self.pace_sleep)
            results[k] = self.session_stat(session, wiredtiger.stat.session.bytes_read)
            c.close()
            session.close()

        # wtthread.Thread sets the current test case in the worker's thread local storage, which
        # the disagg test hooks need when they intercept the worker's calls.
        threads = [Thread(target=worker, args=(k,)) for k in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertNotIn(None, results, 'a scan worker failed, see its traceback above')
        return 1.0 - sum(r for r in results if r is not None) / \
            self.conn_stat(wiredtiger.stat.conn.cache_bytes_read)

    # A backward scan must be broadly covered. Coverage depends on the pre-fetch server winning
    # its race against the scan, so the bound is loose and the drained-bytes check in
    # test_mid_table_start is what carries the regression detection.
    def test_backward_scan(self):
        bwd_scan, bwd_conn = self.scan(backward=True)
        bwd = 1.0 - bwd_scan / bwd_conn
        self.assertGreater(bwd, self.min_coverage, f'backward coverage {bwd:.2f}')

    # A cursor positioned mid-table must not cause pre-fetch reads behind its starting point:
    # once the queue is drained, the connection must have read only the tail the scan visits,
    # however slow the pre-fetch server was.
    def test_mid_table_start(self):
        base_scan, base_conn = self.scan(start_key=self.start_key, prefetch=False)
        self.scan(start_key=self.start_key)
        self.wait_prefetch_drain()
        drained_bytes = self.conn_stat(wiredtiger.stat.conn.cache_bytes_read)
        self.assertLess(drained_bytes, base_conn * 1.1,
            f'{drained_bytes} bytes read against a baseline of {base_conn}')

    # A backward scan starting mid-table must be broadly covered: the pages behind the cursor's
    # starting point must not be queued. See test_backward_scan for the loose bound.
    def test_backward_mid_table_start(self):
        bwd_scan, bwd_conn = self.scan(backward=True, start_key=self.start_key)
        bwd = 1.0 - bwd_scan / bwd_conn
        self.assertGreater(bwd, self.min_coverage, f'backward coverage {bwd:.2f}')

    # Parallel scans must each be broadly covered, in both directions. Four workers can ask for
    # the queue's full capacity between drains; a trigger dropped because the queue was full
    # only delays a worker, so bound the drops instead of forbidding them. See test_backward_scan
    # for the loose coverage bound.
    def test_parallel_scan(self):
        for backward in (False, True):
            cov = self.parallel_scan(backward)
            self.assertGreater(cov, self.min_coverage,
                f'parallel {"backward" if backward else "forward"} coverage {cov:.2f}')
            queued = self.conn_stat(wiredtiger.stat.conn.prefetch_pages_queued)
            full = self.conn_stat(wiredtiger.stat.conn.prefetch_skipped_queue_full)
            self.assertLess(full, queued * 0.1,
                f'{full} of {queued + full} triggers dropped on a full queue')
