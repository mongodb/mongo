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
import wttest
from wiredtiger import stat

# Test that a checkpoint contains a prepared transaction whose prepare timestamp is at or below the
# checkpoint's stable timestamp, when the prepare finishes while the checkpoint starts.
class test_checkpoint41(wttest.WiredTigerTestCase):
    uri = 'table:checkpoint41'
    conn_config = 'precise_checkpoint=true,preserve_prepared=true,statistics=(fast),' + \
        'timing_stress_for_test=[transaction_id_release_delay]'
    iterations = 10
    max_attempts = 200

    def ts(self, t):
        return self.timestamp_str(t)

    def start_prepare(self, session, prepare_ts, prepared_id):
        result = {}
        def prepare():
            try:
                session.prepare_transaction('prepare_timestamp=' + self.ts(prepare_ts) +
                    ',prepared_id=' + self.prepared_id_str(prepared_id))
            except Exception as e:
                result['error'] = e
        thread = threading.Thread(target=prepare)
        thread.start()
        return thread, result

    def prepared_updates(self):
        stat_cursor = self.session.open_cursor('statistics:', None, None)
        value = stat_cursor[stat.conn.txn_prepared_updates][2]
        stat_cursor.close()
        return value

    # Return the prepared IDs found in a copy of the database taken from its last checkpoint,
    # rolling each of them back.
    def prepared_ids_in_checkpoint(self, backup_dir, rollback_ts):
        self.backup(backup_dir)
        conn = self.wiredtiger_open(backup_dir, self.conn_config)
        discover_session = conn.open_session()
        claim_session = conn.open_session()
        discover = discover_session.open_cursor('prepared_discover:')
        prepared_ids = []
        while discover.next() == 0:
            prepared_id = discover.get_key()
            prepared_ids.append(prepared_id)
            claim_session.begin_transaction('claim_prepared_id=' + self.prepared_id_str(prepared_id))
            claim_session.rollback_transaction('rollback_timestamp=' + self.ts(rollback_ts))
        discover.close()
        conn.close()
        return prepared_ids

    def test_checkpoint_includes_concurrent_prepare(self):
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
                'too few prepares were running when their checkpoint started: ' + str(in_flight))
            prepare_ts = 10 * attempt
            stable_ts = prepare_ts + 2
            resolve_ts = prepare_ts + 5
            writer.begin_transaction()
            cursor[attempt] = 'value'
            prepared_before = self.prepared_updates()
            thread, result = self.start_prepare(writer, prepare_ts, attempt)
            # The stable timestamp must stay below the prepare timestamp until the prepare has
            # processed its updates.
            deadline = time.time() + 120
            while self.prepared_updates() == prepared_before:
                self.assertNotIn('error', result)
                self.assertLess(time.time(), deadline, 'the prepare did not process its update')
                time.sleep(0.001)
            self.conn.set_timestamp('stable_timestamp=' + self.ts(stable_ts))
            running = thread.is_alive()
            self.session.checkpoint()
            thread.join()
            self.assertNotIn('error', result)
            if running:
                in_flight += 1

            found = self.prepared_ids_in_checkpoint('backup.' + str(attempt), resolve_ts)
            writer.rollback_transaction('rollback_timestamp=' + self.ts(resolve_ts))
            self.assertEqual(found, [attempt],
                'checkpoint is missing a prepared transaction at or below its stable timestamp, ' +
                'attempt ' + str(attempt))
