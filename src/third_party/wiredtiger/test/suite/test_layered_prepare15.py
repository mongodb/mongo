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

# Prepared transactions are still open when the node steps down. Until its owner resolves it, each
# one conflicts with the follower's readers and writers of the keys it wrote. Its resolution must be
# visible to the follower's readers and must survive a later step-up.
@disagg_test_class
class test_layered_prepare15(LayeredStepdownMixin, wttest.WiredTigerTestCase):
    uris = ['layered:test_layered_prepare15_a', 'layered:test_layered_prepare15_b']
    old_value = 'old-value'
    new_value = 'new-value'
    prepare_ts = 20
    step_down_ts = 25
    # A step-down timestamp the prepared transactions begin after.
    window_ts = 15
    # Step-down timestamps of successive role round trips the prepared transactions stay open
    # across.
    round_trip_ts = [25, 26, 27]
    # A later step-down timestamp the prepared transactions resolve after.
    resolve_window_ts = 28
    # Each prepared transaction writes these (table, key number) pairs and resolves at its own
    # timestamp. No transaction writes key 2.
    txn_writes = [[(0, 1), (0, 3), (1, 1)], [(0, 4), (1, 3), (1, 4)]]
    resolve_ts = [30, 32]
    untouched = 'key2'

    disagg_storages = gen_disagg_storages(disagg_only=True)
    step_downs = [
        ('blocking', dict(async_step_down=False)),
        ('async', dict(async_step_down=True)),
    ]
    # Whether each prepared transaction commits.
    resolutions = [
        ('commit', dict(commits=[True, True])),
        ('rollback', dict(commits=[False, False])),
        ('commit_and_rollback', dict(commits=[True, False])),
    ]
    preserve = [
        ('preserve_prepared', dict(preserve_prepared=True)),
        ('no_preserve_prepared', dict(preserve_prepared=False)),
    ]
    operations = [
        ('update', dict(operation='update')),
        ('remove', dict(operation='remove')),
        ('insert', dict(operation='insert')),
        ('modify', dict(operation='modify')),
    ]
    mirroring = [
        ('mirroring', dict(write_mirroring=True)),
        ('no_mirroring', dict(write_mirroring=False)),
    ]
    scenarios = make_scenarios(
        disagg_storages, step_downs, resolutions, preserve, operations, mirroring)

    def conn_config(self):
        return 'statistics=(all),precise_checkpoint=true,' + \
            f'preserve_prepared={str(self.preserve_prepared).lower()},' + \
            'disaggregated=(role="leader",' + \
            f'stepdown_write_mirroring={str(self.write_mirroring).lower()})'

    def initial(self):
        return {f'key{n}': self.old_value for n in range(1, 6)}

    # The key a prepared transaction writes for a key number. Inserts create new keys.
    def key(self, n):
        return f'new{n}' if self.operation == 'insert' else f'key{n}'

    # Each table's contents once the given prepared transactions have been resolved.
    def expected(self, resolved):
        tables = [self.initial() for _ in self.uris]
        for txn in resolved:
            if not self.commits[txn]:
                continue
            for table, n in self.txn_writes[txn]:
                if self.operation == 'remove':
                    del tables[table][self.key(n)]
                else:
                    tables[table][self.key(n)] = self.new_value
        return tables

    def write_prepared(self, cursor, key):
        if self.operation == 'remove':
            cursor.set_key(key)
            self.assertEqual(cursor.remove(), 0)
        elif self.operation == 'modify':
            # Modify the key twice so its value is built from more than one change.
            for prefix in ('mid', 'new'):
                cursor.set_key(key)
                self.assertEqual(cursor.modify([wiredtiger.Modify(prefix, 0, 3)]), 0)
        else:
            # Write the key twice so the transaction holds more than one update for it.
            cursor[key] = 'intermediate'
            cursor[key] = self.new_value

    # Leave the prepared transactions open in the returned sessions. Given a step-down timestamp,
    # set it before they begin.
    def prepare(self, window_ts=None):
        self.set_global_ts(1, 1)
        for uri in self.uris:
            self.session.create(uri, 'key_format=S,value_format=S')
            self.write_at(uri, self.initial(), 10)
        self.set_global_ts(10, 10)
        self.session.checkpoint()
        if window_ts is not None:
            self.set_step_down_ts(window_ts)

        sessions = []
        for txn, writes in enumerate(self.txn_writes):
            session = self.conn.open_session()
            cursors = [session.open_cursor(uri) for uri in self.uris]
            session.begin_transaction()
            for table, n in writes:
                self.write_prepared(cursors[table], self.key(n))
            for cursor in cursors:
                cursor.close()
            session.prepare_transaction(
                'prepare_timestamp=' + self.timestamp_str(self.prepare_ts) +
                ',prepared_id=' + self.prepared_id_str(txn + 1))
            sessions.append(session)
        return sessions

    def step_down(self, ts=None):
        ts = self.step_down_ts if ts is None else ts
        if self.async_step_down:
            self.set_step_down_ts(ts)
            self.complete_step_down(ts)
        else:
            self.set_global_ts(10, ts)
            self.session.checkpoint()
            self.conn.reconfigure('disaggregated=(role="follower")')

    # Step down and back up once per timestamp. The prepared transactions keep conflicting in
    # both roles.
    def round_trips(self, timestamps):
        for ts in timestamps:
            self.step_down(ts)
            self.check_conflicts([0, 1])
            self.conn.reconfigure('disaggregated=(role="leader")')
            self.check_conflicts([0, 1])

    def resolve(self, sessions, txn):
        ts = self.timestamp_str(self.resolve_ts[txn])
        if self.commits[txn]:
            sessions[txn].commit_transaction(f'commit_timestamp={ts},durable_timestamp={ts}')
        else:
            sessions[txn].rollback_transaction(f'rollback_timestamp={ts}')
        sessions[txn].close()

    # The value of a key, or None if it does not exist.
    def search(self, cursor, key):
        cursor.set_key(key)
        return cursor.get_value() if cursor.search() == 0 else None

    # The value a new transaction reads for a key.
    def read_key(self, uri, key, read_ts):
        session = self.conn.open_session()
        cursor = session.open_cursor(uri)
        session.begin_transaction('read_timestamp=' + self.timestamp_str(read_ts))
        try:
            return self.search(cursor, key)
        finally:
            session.rollback_transaction()
            session.close()

    # A new transaction writes a key.
    def write_key(self, uri, key):
        session = self.conn.open_session()
        cursor = session.open_cursor(uri)
        session.begin_transaction()
        try:
            cursor[key] = 'conflicting'
        finally:
            session.rollback_transaction()
            session.close()

    # New readers and writers conflict with every key of the unresolved transactions, and only
    # with those keys.
    def check_conflicts(self, unresolved):
        for txn in unresolved:
            for table, n in self.txn_writes[txn]:
                uri, key = self.uris[table], self.key(n)
                self.assertRaisesException(wiredtiger.WiredTigerError,
                    lambda: self.read_key(uri, key, self.step_down_ts), '/WT_PREPARE_CONFLICT/')
                self.assertRaisesException(wiredtiger.WiredTigerError,
                    lambda: self.write_key(uri, key), '/WT_ROLLBACK/')
        for uri in self.uris:
            self.assertEqual(self.read_key(uri, self.untouched, self.step_down_ts), self.old_value)

    # New readers see the outcome of a resolved transaction on every key it wrote.
    def check_resolved(self, txn):
        expected = self.expected([txn])
        for table, n in self.txn_writes[txn]:
            self.assertEqual(
                self.read_key(self.uris[table], self.key(n), self.resolve_ts[txn] + 1),
                expected[table].get(self.key(n)))

    def check_tables(self, read_ts, expected):
        for uri, kvs in zip(self.uris, expected):
            self.assertEqual(self.read_kvs_at(uri, read_ts), kvs)

    # Checkpoint the resolutions so the tables can be verified at teardown.
    def checkpoint_resolutions(self):
        self.set_global_ts(10, max(self.resolve_ts))
        self.session.checkpoint()

    # Resolve the prepared transactions after a step-down timestamp is set and past that
    # timestamp, then complete the step-down and step up again.
    def resolve_in_window(self, sessions):
        self.set_step_down_ts(self.resolve_window_ts)
        for txn in range(len(sessions)):
            self.resolve(sessions, txn)
            self.check_resolved(txn)

        self.complete_step_down(self.resolve_window_ts)
        for txn in range(len(sessions)):
            self.check_resolved(txn)
        self.check_tables(min(self.resolve_ts) - 1, self.expected([]))
        self.check_tables(max(self.resolve_ts) + 10, self.expected([0, 1]))

        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_tables(min(self.resolve_ts) - 1, self.expected([]))
        self.check_tables(max(self.resolve_ts) + 10, self.expected([0, 1]))
        self.checkpoint_resolutions()

    def test_prepare_conflicts_on_follower_until_resolved(self):
        sessions = self.prepare()
        self.step_down()

        # Reads below the prepare timestamp are unaffected.
        self.check_tables(self.prepare_ts - 1, self.expected([]))
        self.check_conflicts([0, 1])

        # Resolving one transaction leaves the other one's keys blocked.
        self.resolve(sessions, 0)
        self.check_resolved(0)
        self.check_conflicts([1])

        self.resolve(sessions, 1)
        self.check_resolved(1)
        self.check_tables(min(self.resolve_ts) - 1, self.expected([]))
        self.check_tables(max(self.resolve_ts) + 10, self.expected([0, 1]))

    # A reader that began on the leader keeps reading on the follower. It conflicts with the
    # prepared keys until they are resolved, then reads the values from before the resolution.
    def test_reader_spanning_step_down(self):
        sessions = self.prepare()

        reader = self.conn.open_session()
        cursors = [reader.open_cursor(uri) for uri in self.uris]
        reader.begin_transaction('read_timestamp=' + self.timestamp_str(self.prepare_ts + 1))
        for cursor in cursors:
            self.assertEqual(self.search(cursor, self.untouched), self.old_value)

        self.step_down()

        prepared = [write for writes in self.txn_writes for write in writes]
        for table, n in prepared:
            self.assertRaisesException(wiredtiger.WiredTigerError,
                lambda: self.search(cursors[table], self.key(n)), '/WT_PREPARE_CONFLICT/')
        for cursor in cursors:
            self.assertEqual(self.search(cursor, self.untouched), self.old_value)

        self.resolve(sessions, 0)
        self.resolve(sessions, 1)

        before = self.expected([])
        for table, n in prepared:
            self.assertEqual(self.search(cursors[table], self.key(n)),
                before[table].get(self.key(n)))
        reader.rollback_transaction()
        reader.close()

    def test_resolution_survives_step_up(self):
        sessions = self.prepare()
        self.step_down()
        self.resolve(sessions, 0)
        self.resolve(sessions, 1)

        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_tables(max(self.resolve_ts) + 10, self.expected([0, 1]))
        self.checkpoint_resolutions()

    def test_step_up_before_resolution(self):
        sessions = self.prepare()
        self.step_down()
        self.conn.reconfigure('disaggregated=(role="leader")')

        # The prepared transactions still conflict on the new leader.
        self.check_tables(self.prepare_ts - 1, self.expected([]))
        self.check_conflicts([0, 1])

        self.resolve(sessions, 0)
        self.check_resolved(0)
        self.check_conflicts([1])
        self.resolve(sessions, 1)

        self.check_tables(min(self.resolve_ts) - 1, self.expected([]))
        self.check_tables(max(self.resolve_ts) + 10, self.expected([0, 1]))
        self.checkpoint_resolutions()

    # Transactions that begin after a step-down timestamp is set stay prepared across that
    # step-down, a step-up and a second step-down.
    def test_window_transactions_span_role_round_trip(self):
        sessions = self.prepare(self.window_ts)
        self.complete_step_down(self.window_ts)
        self.check_conflicts([0, 1])

        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_conflicts([0, 1])
        self.step_down()
        self.check_conflicts([0, 1])

        self.resolve(sessions, 0)
        self.check_resolved(0)
        self.check_conflicts([1])
        self.resolve(sessions, 1)
        self.check_resolved(1)

        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_tables(min(self.resolve_ts) - 1, self.expected([]))
        self.check_tables(max(self.resolve_ts) + 10, self.expected([0, 1]))
        self.checkpoint_resolutions()

    # Transactions still prepared after a step-down and a step-up resolve inside the next
    # step-down window, after its timestamp.
    def test_resolve_in_window_after_role_round_trip(self):
        sessions = self.prepare()
        self.step_down()
        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_conflicts([0, 1])
        self.resolve_in_window(sessions)

    # The same for transactions that began after the first step-down timestamp was set.
    def test_window_transactions_resolve_in_later_window(self):
        sessions = self.prepare(self.window_ts)
        self.complete_step_down(self.window_ts)
        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_conflicts([0, 1])
        self.resolve_in_window(sessions)

    # Transactions stay prepared across repeated role round trips, then resolve inside a
    # step-down window after its timestamp.
    def test_resolve_after_repeated_round_trips(self):
        sessions = self.prepare()
        self.round_trips(self.round_trip_ts)
        self.resolve_in_window(sessions)

    # The same for transactions that began after the first step-down timestamp was set.
    def test_window_transactions_resolve_after_repeated_round_trips(self):
        sessions = self.prepare(self.window_ts)
        self.complete_step_down(self.window_ts)
        self.conn.reconfigure('disaggregated=(role="leader")')
        self.round_trips(self.round_trip_ts)
        self.resolve_in_window(sessions)

if __name__ == '__main__':
    wttest.run()
