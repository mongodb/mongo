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

import threading, time
import wiredtiger, wttest
from wiredtiger import stat

# Test that a checkpoint and a reader at all_durable do not miss a commit that finishes while they
# start.
class test_txn_snapshot_release01(wttest.WiredTigerTestCase):
    uri = 'table:txn_snapshot_release01'
    conn_config = 'statistics=(fast),timing_stress_for_test=[transaction_id_release_delay]'
    iterations = 20
    max_attempts = 400

    def ts(self, t):
        return self.timestamp_str(t)

    def commits_started(self):
        stat_cursor = self.session.open_cursor('statistics:', None, None)
        value = stat_cursor[stat.conn.txn_commit][2]
        stat_cursor.close()
        return value

    def start_commit(self, session, commit_ts=None):
        config = None if commit_ts is None else 'commit_timestamp=' + self.ts(commit_ts)
        result = {}
        def commit():
            try:
                session.commit_transaction(config)
            except Exception as e:
                result['error'] = e
        thread = threading.Thread(target=commit)
        thread.start()
        return thread, result

    # A checkpoint must contain a commit at or below its stable timestamp, even when the commit
    # finishes while the checkpoint starts.
    def test_checkpoint_includes_concurrent_commit(self):
        self.session.create(self.uri, 'key_format=i,value_format=S')
        self.conn.set_timestamp('oldest_timestamp=' + self.ts(1))
        self.conn.set_timestamp('stable_timestamp=' + self.ts(1))

        writer = self.conn.open_session()
        cursor = writer.open_cursor(self.uri)
        in_flight = 0
        attempt = 0
        while in_flight < self.iterations:
            attempt += 1
            self.assertLessEqual(attempt, self.max_attempts,
                'too few commits were running when their checkpoint started: ' + str(in_flight))
            commit_ts = attempt + 1
            writer.begin_transaction()
            cursor[attempt] = 'value'
            commits_before = self.commits_started()
            thread, result = self.start_commit(writer, commit_ts)
            # Wait for the commit to start before the stable timestamp moves to it. The commit can
            # still be before its timestamp check: it then fails and the attempt is skipped.
            deadline = time.time() + 120
            while self.commits_started() == commits_before:
                self.assertLess(time.time(), deadline, 'the commit did not start')
                time.sleep(0.001)
            self.conn.set_timestamp('stable_timestamp=' + self.ts(commit_ts))
            running = thread.is_alive()
            self.session.checkpoint()
            thread.join()
            if 'error' in result:
                # The stable timestamp moved before the commit checked it, or between its two checks.
                self.assertIn('Invalid argument', str(result['error']))
                self.ignoreStderrPatternIfExists(
                    '(must be after the stable timestamp|' +
                    'stable timestamp has moved ahead of the commit timestamp)')
                continue
            if running:
                in_flight += 1

            ckpt_cursor = self.session.open_cursor(self.uri, None, 'checkpoint=WiredTigerCheckpoint')
            ckpt_cursor.set_key(attempt)
            self.assertEqual(ckpt_cursor.search(), 0,
                'checkpoint is missing a commit at its stable timestamp, attempt ' + str(attempt))
            ckpt_cursor.close()

    # A transaction that sets its read timestamp to all_durable must see every commit at or below
    # it, including one that was still running when the transaction began.
    def test_all_durable_reader_sees_covered_commit(self):
        self.session.create(self.uri, 'key_format=i,value_format=S')
        self.conn.set_timestamp('oldest_timestamp=' + self.ts(1))

        slow = self.conn.open_session()
        slow_cursor = slow.open_cursor(self.uri)
        later = self.conn.open_session()
        later_cursor = later.open_cursor(self.uri)
        reader = self.conn.open_session()
        reader_cursor = reader.open_cursor(self.uri)

        def all_durable():
            return int(self.conn.query_timestamp('get=all_durable'), 16)

        for i in range(1, 2 * self.iterations + 1):
            slow_ts = 2 * i
            later_ts = 2 * i + 1
            slow.begin_transaction()
            slow_cursor[slow_ts] = 'slow'
            slow.timestamp_transaction('commit_timestamp=' + self.ts(slow_ts))

            # A later commit finishes first, all_durable stays below the slow transaction.
            later.begin_transaction()
            later_cursor[later_ts] = 'later'
            later.commit_transaction('commit_timestamp=' + self.ts(later_ts))
            self.assertLess(all_durable(), slow_ts)

            # The reader begins while the slow transaction is running.
            reader.begin_transaction()
            thread, result = self.start_commit(slow)

            # Wait until all_durable covers the slow commit.
            deadline = time.time() + 10
            read_ts = all_durable()
            while read_ts < later_ts:
                self.assertLess(time.time(), deadline, 'all_durable never covered the slow commit')
                read_ts = all_durable()

            reader.timestamp_transaction('read_timestamp=' + self.ts(read_ts))
            reader_cursor.set_key(slow_ts)
            found = reader_cursor.search()
            reader.rollback_transaction()
            thread.join()
            self.assertNotIn('error', result, str(result))
            self.assertEqual(found, 0,
                'reader at all_durable missed a commit below it, iteration ' + str(i))

    # A transaction that began before another transaction prepared must get a prepare conflict when
    # it then reads the prepared key at the prepare timestamp.
    def test_read_timestamp_after_prepare_conflicts(self):
        self.session.create(self.uri, 'key_format=i,value_format=S')
        self.conn.set_timestamp('oldest_timestamp=' + self.ts(1))

        writer = self.conn.open_session()
        writer_cursor = writer.open_cursor(self.uri)
        reader = self.conn.open_session()
        reader_cursor = reader.open_cursor(self.uri)

        prepare_ts = 2
        writer.begin_transaction()
        writer_cursor[1] = 'value'

        reader.begin_transaction()
        writer.prepare_transaction('prepare_timestamp=' + self.ts(prepare_ts))

        reader.timestamp_transaction('read_timestamp=' + self.ts(prepare_ts))
        reader_cursor.set_key(1)
        self.assertRaisesException(wiredtiger.WiredTigerError,
            lambda: reader_cursor.search(), '/conflict with a prepared update/')
        reader.rollback_transaction()

        writer.timestamp_transaction('commit_timestamp=' + self.ts(prepare_ts + 1))
        writer.commit_transaction('durable_timestamp=' + self.ts(prepare_ts + 1))
