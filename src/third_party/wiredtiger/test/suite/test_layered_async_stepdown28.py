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

import wiredtiger, wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from helper_layered_stepdown import LayeredStepdownMixin
from wtscenario import make_scenarios

# A layered walk merges two constituents. A write or a search makes the walk reposition the
# constituent it is not reading from. If that constituent stops on a prepared key, the walk must
# still return earlier readable keys from the other constituent first, and report the conflict
# only when the prepared key is the next result.
#
# Layout, by rank in walk order:
#   blocked constituent: 10, 20, 80 (prepared), 90    ahead: the walk reaches the prepared key
#                        10, 20 (prepared)            behind: the walk never reaches it
#   other constituent:   30, 50
# Each scenario leaves the walk on 30, so the next step repositions the blocked constituent and
# must return 50 before any conflict.

# Ways to leave the walk on 30 so that its next step repositions the blocked constituent:

def _enter_by_write(test, cursor):
    for rank in (10, 20, 30):
        test.assertEqual(test.step(cursor), (test.key(rank), test.value(rank)))
    # A write in the walk's transaction invalidates the other constituent's position. Write a key
    # the walk has passed, so it doesn't change the expected results.
    test.write(1)

def _enter_by_search(test, cursor):
    cursor.set_key(test.key(30))
    test.assertEqual(cursor.search(), 0)

def _enter_by_search_near(test, cursor):
    cursor.set_key(test.key(30))
    test.assertEqual(cursor.search_near(), 0)

@disagg_test_class
class test_layered_async_stepdown28(LayeredStepdownMixin, wttest.WiredTigerTestCase):
    conn_config = 'statistics=(all),precise_checkpoint=true,' \
        'disaggregated=(role="leader",stepdown_write_mirroring=false)'

    directions = [
        ('next', dict(forward=True)),
        ('prev', dict(forward=False)),
    ]
    # A stable prepare can only roll back, so the commit case blocks ingest instead.
    cases = [
        ('write', dict(enter_walk=_enter_by_write)),
        ('search', dict(enter_walk=_enter_by_search)),
        ('search_near', dict(enter_walk=_enter_by_search_near)),
        ('search_behind', dict(enter_walk=_enter_by_search, ahead=False)),
        ('write_while_blocked', dict(enter_walk=_enter_by_write, write_while_blocked=True)),
        ('ingest_commit', dict(enter_walk=_enter_by_write, stable_blocked=False, commit=True)),
    ]
    stable_blocked = True
    ahead = True
    commit = False
    write_while_blocked = False
    scenarios = make_scenarios(gen_disagg_storages(disagg_only=True), directions, cases)

    test_name = __qualname__
    uri = f'layered:{test_name}'
    prepare_session = None

    # Ranks are in walk order, so the same layout serves both directions.
    def key(self, rank):
        return f'key{rank if self.forward else 100 - rank:02}'

    def prepared_rank(self):
        return 80 if self.ahead else 20

    # Each key's starting value names the constituent that holds it.
    def original_value(self, rank):
        blocked, other = ('stable', 'ingest') if self.stable_blocked else ('ingest', 'stable')
        return other if rank in (30, 50) else blocked

    # The value the walk returns once the prepare is resolved.
    def value(self, rank):
        if rank == self.prepared_rank() and self.commit:
            return 'prepared'
        return self.original_value(rank)

    # Write the layout. Without write mirroring, a write lands in stable before the step-down
    # timestamp and in ingest after it; a prepare follows its transaction's begin.
    def populate(self):
        blocked_ranks = (10, 20, 80, 90) if self.ahead else (10, 20)
        blocked = {self.key(r): self.original_value(r) for r in blocked_ranks}
        other = {self.key(r): self.original_value(r) for r in (30, 50)}
        stable, ingest = (blocked, other) if self.stable_blocked else (other, blocked)

        self.set_global_ts(1, 1)
        self.session.create(self.uri, 'key_format=S,value_format=S')
        self.write_at(self.uri, stable, 10)
        self.set_global_ts(1, 10)
        if self.stable_blocked:
            self.prepare(12)
        self.set_step_down_ts(15)
        self.write_at(self.uri, ingest, 20)
        if not self.stable_blocked:
            self.prepare(30)

    def prepare(self, prepare_ts):
        self.prepare_session = self.conn.open_session()
        cursor = self.prepare_session.open_cursor(self.uri)
        self.prepare_session.begin_transaction()
        cursor[self.key(self.prepared_rank())] = 'prepared'
        self.prepare_session.prepare_transaction(
            'prepare_timestamp=' + self.timestamp_str(prepare_ts))
        cursor.close()

    # Resolve the prepare, if it is still pending.
    def resolve(self):
        if self.prepare_session is None:
            return
        if self.commit:
            self.prepare_session.commit_transaction(
                'commit_timestamp=' + self.timestamp_str(32) +
                ',durable_timestamp=' + self.timestamp_str(32))
        else:
            self.prepare_session.rollback_transaction()
        self.prepare_session.close()
        self.prepare_session = None

    # Write a key through another cursor in the walk's transaction.
    def write(self, rank):
        writer = self.session.open_cursor(self.uri)
        writer[self.key(rank)] = 'written'
        writer.close()

    # Step the walk, returning the key and value, or the outcome when there is none.
    def step(self, cursor):
        try:
            ret = cursor.next() if self.forward else cursor.prev()
        except wiredtiger.WiredTigerError as e:
            self.assertIn(wiredtiger.wiredtiger_strerror(wiredtiger.WT_PREPARE_CONFLICT), str(e))
            return 'conflict'
        if ret == wiredtiger.WT_NOTFOUND:
            return 'notfound'
        self.assertEqual(ret, 0)
        return (cursor.get_key(), cursor.get_value())

    # While the walk is blocked, write a key between 50 and the blocked key. As with a btree
    # cursor, the write is behind the blocked position, so the walk keeps conflicting and later
    # does not return it.
    def write_behind_blocked_key(self, cursor):
        self.write(60)
        self.assertEqual(self.step(cursor), 'conflict')

    def check_step(self, cursor, rank):
        self.assertEqual(self.step(cursor), (self.key(rank), self.value(rank)))

    def test_continue_past_repositioning_conflict(self):
        self.populate()
        cursor = self.session.open_cursor(self.uri)
        self.session.begin_transaction('read_timestamp=' + self.timestamp_str(35))

        self.enter_walk(self, cursor)
        self.assertEqual((cursor.get_key(), cursor.get_value()), (self.key(30), self.value(30)))

        # The other constituent's next key comes first, before any conflict.
        self.check_step(cursor, 50)

        if self.ahead:
            self.assertEqual(self.step(cursor), 'conflict')
            if self.write_while_blocked:
                self.write_behind_blocked_key(cursor)
            self.resolve()
            for rank in (80, 90):
                self.check_step(cursor, rank)

        self.assertEqual(self.step(cursor), 'notfound')

        if self.write_while_blocked:
            # Continuing skipped the write, but it remains visible to this transaction.
            cursor.set_key(self.key(60))
            self.assertEqual(cursor.search(), 0)
            self.assertEqual(cursor.get_value(), 'written')

        # Resolve the prepared key that a behind-key walk never reached.
        self.resolve()

if __name__ == '__main__':
    wttest.run()
