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

import wttest
from helper import simulate_crash_restart
from wiredtiger import stat

# test_rollback_to_stable48.py
# Startup rollback to stable truncates the history store range of every non-timestamped table. It
# visits tables in metadata URI order, which need not match btree ID order. When a later table has
# a smaller btree ID, its truncate positions a cursor just past its own range, which is the start
# of the range an earlier truncate already fast-deleted. That walk must not turn the deleted pages
# into empty in-memory pages, or every later history store insert near that range walks all of
# them.
class test_rollback_to_stable48(wttest.WiredTigerTestCase):
    conn_config = 'cache_size=1GB,statistics=(all)'

    # Created first, so it gets the smaller btree ID, but its URI sorts last.
    uri_small_id = 'table:rollback_to_stable48_z'
    # Created second, so it gets the larger btree ID, but its URI sorts first.
    uri_large_id = 'table:rollback_to_stable48_a'

    nrows = 50000
    nsmall_updates = 1000
    nupdate_after_restart = 5000
    value = 'v' * 400

    def get_stat(self, stat_key):
        stat_cursor = self.session.open_cursor('statistics:')
        val = stat_cursor[stat_key][2]
        stat_cursor.close()
        return val

    def update_large(self, cursor, first, last, suffix):
        for i in range(first, last + 1):
            if i % 1000 == first % 1000:
                self.session.begin_transaction()
            cursor[i] = self.value + suffix
            if i % 1000 == (first + 999) % 1000 or i == last:
                self.session.commit_transaction()

    def test_rollback_to_stable48(self):
        for uri in (self.uri_small_id, self.uri_large_id):
            self.session.create(uri, 'key_format=Q,value_format=S')
        self.conn.set_timestamp('oldest_timestamp=' + self.timestamp_str(1) +
            ',stable_timestamp=' + self.timestamp_str(1))

        # Write base values without timestamps and checkpoint them.
        large = self.session.open_cursor(self.uri_large_id)
        small = self.session.open_cursor(self.uri_small_id)
        self.update_large(large, 1, self.nrows, '0')
        small[1] = self.value + '0'
        self.session.checkpoint()

        # Pin a snapshot so the next round of updates pushes the older versions of both tables
        # into the history store at checkpoint.
        pinned = self.conn.open_session()
        pinned.begin_transaction()
        pinned_cursor = pinned.open_cursor(self.uri_large_id)
        pinned_cursor.set_key(1)
        self.assertEqual(pinned_cursor.search(), 0)

        self.update_large(large, 1, self.nrows, '1')
        for i in range(self.nsmall_updates):
            small[1] = self.value + 'u' + str(i)
        large.close()
        small.close()
        self.session.checkpoint()

        # Crash with the snapshot still pinned. Neither table has a durable timestamp, so startup
        # rollback to stable truncates both history store ranges.
        simulate_crash_restart(self, '.', 'RESTART')

        hs_truncates = self.get_stat(stat.conn.cache_hs_btree_truncate)
        fast_deleted = self.get_stat(stat.conn.cursor_truncate_fast_delete_pages)
        startup_hs_requests = self.get_stat(stat.conn.cache_pages_requested_hs)
        self.pr('startup: hs truncates {} fast-deleted pages {} hs page requests {}'.format(
            hs_truncates, fast_deleted, startup_hs_requests))
        self.assertEqual(hs_truncates, 2)
        self.assertGreater(fast_deleted, 100)

        # The untimestamped updates survive rollback to stable.
        large = self.session.open_cursor(self.uri_large_id)
        large.set_key(self.nrows)
        self.assertEqual(large.search(), 0)
        self.assertEqual(large.get_value(), self.value + '1')

        # Write history store records next to the deleted run: pin a snapshot, update the large
        # table again and evict the updated pages.
        pinned = self.conn.open_session()
        pinned.begin_transaction()
        pinned_cursor = pinned.open_cursor(self.uri_large_id)
        pinned_cursor.set_key(1)
        self.assertEqual(pinned_cursor.search(), 0)
        self.update_large(large, 1, self.nupdate_after_restart, '2')
        large.close()

        hs_inserts_before = self.get_stat(stat.conn.cache_hs_insert)
        hs_requests_before = self.get_stat(stat.conn.cache_pages_requested_hs)
        evict_cursor = self.session.open_cursor(self.uri_large_id, None, 'debug=(release_evict)')
        for i in range(1, self.nupdate_after_restart + 1, 50):
            evict_cursor.set_key(i)
            self.assertEqual(evict_cursor.search(), 0)
            evict_cursor.reset()
        evict_cursor.close()
        hs_inserts = self.get_stat(stat.conn.cache_hs_insert) - hs_inserts_before
        hs_requests = self.get_stat(stat.conn.cache_pages_requested_hs) - hs_requests_before
        self.pr('eviction: hs inserts {} hs page requests {}'.format(hs_inserts, hs_requests))
        self.assertGreater(hs_inserts, 0)

        pinned.rollback_transaction()
        pinned.close()

        # Crossing the deleted run at startup would request each deleted page about three times.
        self.assertLess(startup_hs_requests, fast_deleted)
        # Each insert walking the empty run would request about twice the fast-deleted pages.
        self.assertLess(hs_requests / hs_inserts, fast_deleted / 4)

if __name__ == '__main__':
    wttest.run()
