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

import threading, time, wiredtiger, wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from helper_layered_stepdown import LayeredStepdownMixin
from wtscenario import make_scenarios

# The writes attempted against a key whose prepared transaction is being committed.

def _insert(cursor, key):
    cursor[key] = 'inserted'

def _modify(cursor, key):
    cursor.set_key(key)
    cursor.modify([wiredtiger.Modify('X', 0, 1)])

def _remove(cursor, key):
    cursor.set_key(key)
    cursor.remove()

def _reserve(cursor, key):
    cursor.set_key(key)
    cursor.reserve()

def _update(cursor, key):
    cursor.set_key(key)
    cursor.set_value('updated')
    cursor.update()

# A transaction prepared before the step-down timestamp is set and committed after it has its
# update on both constituents, and the commit resolves the stable one before the ingest one. A
# write to the same key arriving between the two must fail with WT_ROLLBACK, whether or not it is
# mirrored to the stable table, and succeed when retried after the commit.
@disagg_test_class
class test_layered_async_stepdown29(LayeredStepdownMixin, wttest.WiredTigerTestCase):
    # The stress point pauses a prepared commit for a second after each update it resolves, which
    # holds it between the two constituents for long enough to write the key.
    conn_base_config = 'statistics=(all),precise_checkpoint=true,' \
        'timing_stress_for_test=[prepare_resolution_2],'

    def conn_config(self):
        mirroring = str(self.write_mirroring).lower()
        return self.conn_base_config + \
            f'disaggregated=(role="leader",stepdown_write_mirroring={mirroring})'

    mirroring = [
        ('mirrored', dict(write_mirroring=True)),
        ('ingest_only', dict(write_mirroring=False)),
    ]

    ops = [
        ('insert', dict(op=_insert, expected='inserted')),
        ('modify', dict(op=_modify, expected='Xrepared')),
        ('remove', dict(op=_remove, expected=None)),
        ('reserve', dict(op=_reserve, expected='prepared')),
        ('update', dict(op=_update, expected='updated')),
    ]

    disagg_storages = gen_disagg_storages(disagg_only=True)
    scenarios = make_scenarios(disagg_storages, mirroring, ops)

    test_name = __qualname__
    uri = f'layered:{test_name}'

    # A write that misses the pause proves nothing, so each key is one attempt at landing in it.
    attempts = 3
    poll_timeout = 120

    # Whether a constituent's update to the key belongs to a prepared transaction not yet resolved.
    def is_prepared(self, session, cursor, key):
        session.begin_transaction()
        cursor.set_key(key)
        try:
            cursor.search()
            return False
        except wiredtiger.WiredTigerError as e:
            if wiredtiger.wiredtiger_strerror(wiredtiger.WT_PREPARE_CONFLICT) not in str(e):
                raise
            return True
        finally:
            session.rollback_transaction()
            cursor.reset()

    def commit_prepared(self, session, commit_ts, errors):
        try:
            session.commit_transaction('commit_timestamp=' + self.timestamp_str(commit_ts) +
                ',durable_timestamp=' + self.timestamp_str(commit_ts))
        except Exception as e:
            errors.append(e)

    def test_mirrored_write_during_prepared_commit(self):
        self.set_global_ts(1, 1)
        self.session.create(self.uri, 'key_format=S,value_format=S')

        keys = ['key%d' % i for i in range(self.attempts)]
        self.write_at(self.uri, {key: 'initial' for key in keys}, 10)
        self.set_global_ts(1, 10)

        # Prepare one transaction per key before the step-down timestamp is set, to commit after.
        prepared = []
        for key in keys:
            session = self.conn.open_session()
            cursor = session.open_cursor(self.uri, None, None)
            session.begin_transaction()
            cursor[key] = 'prepared'
            session.prepare_transaction('prepare_timestamp=' + self.timestamp_str(20))
            prepared.append((session, cursor))
        self.set_step_down_ts(30)

        probe = self.conn.open_session('debug=(allow_internal_access=true)')
        stable_probe = probe.open_cursor(self.stable_uri(self.uri), None, None)
        ingest_probe = probe.open_cursor(self.ingest_uri(self.uri), None, None)
        cursor = self.session.open_cursor(self.uri, None, None)

        written_key = None
        while written_key is None and len(prepared) > 0:
            key = keys[self.attempts - len(prepared)]
            prepare_session, prepare_cursor = prepared.pop(0)
            errors = []
            commit_thread = threading.Thread(target=self.commit_prepared,
                args=(prepare_session, 40, errors))
            commit_thread.start()

            # The commit is paused between the constituents once stable reads as committed.
            deadline = time.time() + self.poll_timeout
            while self.is_prepared(probe, stable_probe, key):
                self.assertLess(time.time(), deadline, 'the commit never resolved the stable table')

            self.session.begin_transaction()
            try:
                self.op(cursor, key)
                rolled_back = False
            except wiredtiger.WiredTigerError as e:
                self.assertTrue(self.is_rollback(e), str(e))
                rolled_back = True
            self.session.rollback_transaction()

            # The write met the pause only if ingest is still prepared now that it has returned.
            paused = self.is_prepared(probe, ingest_probe, key)

            commit_thread.join()
            self.assertEqual(errors, [])
            prepare_cursor.close()
            prepare_session.close()

            if paused:
                self.assertTrue(rolled_back, 'a write between the two resolutions must roll back')
                written_key = key

        self.assertIsNotNone(written_key,
            'no write landed while a commit was between the two constituents')
        for prepare_session, prepare_cursor in prepared:
            prepare_session.rollback_transaction()
            prepare_cursor.close()
            prepare_session.close()

        # Retried after the commit, the write applies to the committed value.
        self.session.begin_transaction()
        self.op(cursor, written_key)
        self.session.commit_transaction('commit_timestamp=' + self.timestamp_str(50))
        cursor.close()

        self.assertEqual(self.read_kvs_at(self.uri, 60).get(written_key), self.expected)
        # Without mirroring the stable table keeps the value the prepared transaction committed.
        self.assertEqual(self.read_kvs_at(self.stable_uri(self.uri), 60).get(written_key),
            self.expected if self.stable_has_step_down_writes() else 'prepared')
        # A removed key is held as a value on ingest, so compare ingest only when the key remains.
        if self.expected is not None:
            self.assertEqual(
                self.read_kvs_at(self.ingest_uri(self.uri), 60).get(written_key), self.expected)

        stable_probe.close()
        ingest_probe.close()
        probe.close()

        # The retried write survives the step-down.
        self.complete_step_down(30)
        self.assertEqual(self.read_kvs_at(self.uri, 60).get(written_key), self.expected)

if __name__ == '__main__':
    wttest.run()
