#!/usr/bin/env python3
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
#
# Tests of the next raw key/value batch API on values that have to be
# materialized.


import wiredtiger, wttest
from wtscenario import make_scenarios

class test_cursor29(wttest.WiredTigerTestCase):
    nrows = 300
    first_modify_offset = 12
    modify_len = 4

    conn_config = 'statistics=(all)'

    tables = [
        ('file', dict(uri='file:test_cursor29.wt')),
        ('table', dict(uri='table:test_cursor29')),
    ]

    sizes = [
        ('batch1', dict(batch_size=1)),
        ('batch7', dict(batch_size=7)),
        ('batch64', dict(batch_size=64)),
    ]

    scenarios = make_scenarios(tables, sizes)

    def key(self, i):
        return f'key{i:06d}'

    # The row number sits in the first 10 bytes, which the modifies never touch, so a value
    # that ends up in the wrong slot can't be mistaken for the right one.
    def base_value(self, i, padding=100):
        return f'row{i:06d}_' + 'x' * padding

    def apply_round(self, value, r):
        off = self.first_modify_offset + r * self.modify_len
        return value[:off] + chr(ord('A') + r) * self.modify_len + value[off + self.modify_len:]

    def expected(self, rounds, nrows=None, padding=100):
        rows = []
        for i in range(self.nrows if nrows is None else nrows):
            value = self.base_value(i, padding)
            for r in range(rounds):
                value = self.apply_round(value, r)
            rows.append((self.key(i), value))
        return rows

    def decode(self, raw):
        return raw.rstrip(b'\x00').decode()

    def create(self, extra=''):
        self.session.create(self.uri, 'key_format=S,value_format=S' + extra)

    def insert_base(self, ts=None, nrows=None, padding=100):
        cursor = self.session.open_cursor(self.uri)
        self.session.begin_transaction()
        for i in range(self.nrows if nrows is None else nrows):
            cursor[self.key(i)] = self.base_value(i, padding)
        self.session.commit_transaction(f'commit_timestamp={self.timestamp_str(ts)}' if ts else None)
        cursor.close()

    def modify_round(self, r, ts=None):
        # Have each round touch different bytes so we can detect that each individual modify has
        # been correctly applied. (If they all touched the same bytes, an intermediate one could
        # disappear and we wouldn't be able to tell.)
        mod = wiredtiger.Modify(chr(ord('A') + r) * self.modify_len,
            self.first_modify_offset + r * self.modify_len, self.modify_len)
        cursor = self.session.open_cursor(self.uri)
        self.session.begin_transaction()
        for i in range(self.nrows):
            cursor.set_key(self.key(i))
            self.assertEqual(cursor.modify([mod]), 0)
        self.session.commit_transaction(f'commit_timestamp={self.timestamp_str(ts)}' if ts else None)
        cursor.close()

    # Reset a cursor on every row so the page it was positioned on is evicted.
    def evict_all(self):
        session = self.conn.open_session()
        session.begin_transaction()
        cursor = session.open_cursor(self.uri, None, 'debug=(release_evict)')
        for i in range(self.nrows):
            cursor.set_key(self.key(i))
            self.assertEqual(cursor.search(), 0)
            cursor.reset()
        session.rollback_transaction()
        cursor.close()
        session.close()

    def read_batches(self, cursor):
        batches = []
        while True:
            batch = cursor.next_raw_key_value_batch(self.batch_size)
            if not batch:
                return batches
            batches.append(batch)

    def read_all(self):
        cursor = self.session.open_cursor(self.uri)
        batches = self.read_batches(cursor)
        cursor.close()
        if self.batch_size > 1 and not self.runningHook('disagg'):
            # FIXME-WT-19177 layered tables not batching yet
            self.assertGreater(max(len(b) for b in batches), 1)
        return [(self.decode(k), self.decode(v)) for batch in batches for k, v in batch]

    # The visible value of every row is a chain of modifies on top of an in-memory value.
    def test_modify_in_memory(self):
        self.create()
        self.insert_base()
        for r in range(2):
            self.modify_round(r)
        self.assertEqual(self.read_all(), self.expected(2))

    # As above, but the base of each chain is the on-page value.
    def test_modify_over_on_disk_base(self):
        self.create()
        self.insert_base()
        self.session.checkpoint()
        self.reopen_conn()
        for r in range(2):
            self.modify_round(r)
        self.assertEqual(self.read_all(), self.expected(2))

    def test_next_after_batch(self):
        self.create()
        self.insert_base()
        for r in range(2):
            self.modify_round(r)
        expected = self.expected(2)
        cursor = self.session.open_cursor(self.uri)
        batch = cursor.next_raw_key_value_batch(self.batch_size)
        rows = [(self.decode(k), self.decode(v)) for k, v in batch]
        self.assertEqual(rows, expected[:len(rows)])

        # The cursor is positioned on the last row of the batch and carries on from there.
        self.assertEqual((cursor.get_key(), cursor.get_value()), expected[len(rows) - 1])
        for key, value in expected[len(rows):]:
            self.assertEqual(cursor.next(), 0)
            self.assertEqual((cursor.get_key(), cursor.get_value()), (key, value))
        self.assertEqual(cursor.next(), wiredtiger.WT_NOTFOUND)

    # Older versions of each row come back from the history store, some as reconstructed modifies.
    def test_history_store(self):
        if self.runningHook('disagg'):
            self.skipTest('history store reads are not exercised under disagg')

        self.conn.set_timestamp(
            f'oldest_timestamp={self.timestamp_str(1)},stable_timestamp={self.timestamp_str(1)}')
        self.create()
        self.insert_base(ts=10)
        self.modify_round(0, ts=20)
        self.modify_round(1, ts=30)
        self.conn.set_timestamp(f'stable_timestamp={self.timestamp_str(30)}')
        self.session.checkpoint()
        self.assertStatGreaterSoon(wiredtiger.stat.conn.cache_hs_insert, 0)
        self.evict_all()

        for read_ts, rounds in ((10, 0), (20, 1), (30, 2)):
            hs_reads = self.get_stat(wiredtiger.stat.conn.cache_hs_read)
            self.session.begin_transaction(f'read_timestamp={self.timestamp_str(read_ts)}')
            rows = self.read_all()
            self.session.rollback_transaction()
            self.assertEqual(rows, self.expected(rounds))
            if rounds < 2:
                self.assertGreater(self.get_stat(wiredtiger.stat.conn.cache_hs_read), hs_reads)

    # Values too big for a leaf page are overflow items, which are read into a buffer.
    def test_overflow_values(self):
        if self.runningHook('disagg'):
            self.skipTest('overflow items are not written under disagg')

        nrows, padding = 100, 2000
        self.create(',leaf_page_max=4KB,leaf_value_max=1KB')
        self.insert_base(nrows=nrows, padding=padding)
        self.session.checkpoint()
        self.assertStatGreaterSoon(wiredtiger.stat.dsrc.rec_overflow_value, 0, uri=self.uri)
        self.reopen_conn()
        self.assertEqual(self.read_all(), self.expected(0, nrows=nrows, padding=padding))
