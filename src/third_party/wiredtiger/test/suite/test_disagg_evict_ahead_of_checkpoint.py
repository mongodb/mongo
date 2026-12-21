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


import threading, time
import wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from wtscenario import make_scenarios
from wtthread import checkpoint_thread
from wiredtiger import stat

# test_disagg_evict_ahead_of_checkpoint.py
#   While a checkpoint is running but has not yet reached a table, the eviction server should queue
#   that table's dirty pages even when they hold updates newer than the checkpoint and have few
#   changes. Eviction then writes the image the checkpoint would write, so the checkpoint reuses it
#   instead of writing the page itself.
@disagg_test_class
class test_disagg_evict_ahead_of_checkpoint(wttest.WiredTigerTestCase):
    ntables = 20
    nrows = 400
    value_size = 500

    # A small dirty target keeps the eviction server looking for dirty pages. The triggers stay high
    # so application threads don't evict. Nothing is evictable before the first stable timestamp.
    conn_config = 'cache_size=50MB,statistics=(all),precise_checkpoint=true,' \
        'eviction_dirty_target=64KB,eviction_dirty_trigger=40,' \
        'eviction_updates_target=2,eviction_updates_trigger=30,' \
        'eviction=(threads_min=2,threads_max=2),disaggregated=(role="leader"),'

    disagg_storages = gen_disagg_storages(disagg_only=True)
    scenarios = make_scenarios(disagg_storages)

    def read_stat(self, stat_key):
        with wttest.open_cursor(self.session, "statistics:") as stat_cursor:
            return stat_cursor[stat_key][2]

    def uri(self, t):
        return f'layered:test_disagg_evict_ahead_{t}'

    def write(self, value, ts, nkeys):
        for t in range(self.ntables):
            c = self.session.open_cursor(self.uri(t))
            for i in range(nkeys):
                self.session.begin_transaction()
                c[f'key{i:08d}'] = value
                self.session.commit_transaction(f'commit_timestamp={self.timestamp_str(ts)}')
            c.close()

    def test_evict_ahead_of_checkpoint(self):
        for t in range(self.ntables):
            self.session.create(self.uri(t),
                'key_format=S,value_format=S,leaf_page_max=8KB,internal_page_max=8KB')

        self.write("a" * self.value_size, 100, self.nrows)
        self.conn.set_timestamp(f'stable_timestamp={self.timestamp_str(100)}')
        self.session.checkpoint()

        # From here on, change one key per table, so each dirty page has few changes. This first
        # change is one the coming checkpoint can see, so the pages queued ahead of it are ones it
        # would write.
        self.write("b" * self.value_size, 150, 1)
        self.conn.set_timestamp(f'stable_timestamp={self.timestamp_str(150)}')

        queued_stat = stat.conn.eviction_server_pages_queued_ahead_of_checkpoint
        queued_before = self.read_stat(queued_stat)

        # Stall only this checkpoint, after it takes its snapshot and before it visits any table.
        self.conn.reconfigure('timing_stress_for_test=[checkpoint_slow]')
        ckpt_done = threading.Event()
        ckpt_thread = checkpoint_thread(self.conn, ckpt_done, checkpoint_count_max=1)
        try:
            ckpt_thread.start()

            deadline = time.time() + 60
            while self.read_stat(stat.conn.checkpoint_snapshot_acquired) == 0:
                self.assertLess(time.time(), deadline,
                    'timed out waiting for the checkpoint to acquire its snapshot')
                time.sleep(0.1)

            # Change each table in a way the running checkpoint cannot see. Check that eviction
            # queues a changed page, since the checkpoint has not reached its table yet.
            self.write("c" * self.value_size, 200, 1)

            # Pages can only be queued ahead of the checkpoint while it runs. Check whether it is
            # still running before reading how many pages were queued. In the other order, a page
            # queued just before the checkpoint finishes would be reported as a failure.
            while True:
                running = self.read_stat(stat.conn.checkpoint_snapshot_acquired) == 1
                if self.read_stat(queued_stat) > queued_before:
                    break
                self.assertTrue(running,
                    'the checkpoint finished before the eviction server queued a page ahead of it')
                time.sleep(0.1)
        finally:
            ckpt_done.set()
            ckpt_thread.join()
            self.conn.reconfigure('timing_stress_for_test=[]')

if __name__ == '__main__':
    wttest.run()
