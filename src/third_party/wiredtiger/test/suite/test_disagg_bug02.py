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

# Regression test: a follower steps up while more than half of its cache holds updates it applied
# since the last checkpoint it picked up.
#
# A follower keeps those updates in its cache until a checkpoint it picks up covers them. Stepping
# up writes them to the stable tables, and what it writes also stays in the cache until the page
# service has materialized it. The step-up therefore holds the updates in the cache twice and takes
# the cache over its limit.

import wiredtiger, wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from wtscenario import make_scenarios

@disagg_test_class
class test_disagg_bug02(wttest.WiredTigerTestCase):
    # This was seen on a cluster whose leader ran on a larger instance than its followers and so had
    # a larger cache: what the leader wrote between two checkpoints was a small part of its own
    # cache and most of a follower's.
    follower_cache_size = 10 * 1024 * 1024
    leader_cache_size = 4 * follower_cache_size
    conn_config = f'cache_size={leader_cache_size},disaggregated=(role="leader")'

    scenarios = make_scenarios(gen_disagg_storages(disagg_only=True))

    uris = [f'layered:{__qualname__}_1', f'layered:{__qualname__}_2']
    nrows = 10000
    old_value = 'a' * 1000
    new_value = 'b' * 1000

    def write(self, session, keys, value, timestamp):
        cursors = [session.open_cursor(uri) for uri in self.uris]
        for key in keys:
            with self.transaction(session=session, commit_timestamp=timestamp):
                for cursor in cursors:
                    cursor[key] = value
        for cursor in cursors:
            cursor.close()

    def test_step_up_exceeds_cache(self):
        # One drain thread, so that the step-up handles the two tables one after the other and
        # starts the second with the cache already over its limit to trigger the eviction lock.
        conn_follower = self.wiredtiger_open('follower', self.extensionsConfig() +
            f',create,statistics=(all),cache_size={self.follower_cache_size},' +
            'disaggregated=(role="follower",drain_threads=1)')
        follower_session = conn_follower.open_session()
        for uri in self.uris:
            self.session.create(uri, 'key_format=i,value_format=S')
            follower_session.create(uri, 'key_format=i,value_format=S')

        # Populate the baseline and pick it up on the follower
        self.write(self.session, range(self.nrows), self.old_value, 1)
        self.session.checkpoint()
        (meta, checkpoint_lsn) = self.disagg_get_checkpoint_install()
        conn_follower.reconfigure(f'disaggregated=(checkpoint_meta="{meta}",' +
            f'checkpoint_lsn={checkpoint_lsn},last_materialized_lsn={checkpoint_lsn})')

        # The leader updates every third checkpointed row, a little under two thirds of the
        # follower's cache size in total, and the follower applies the same updates.
        updated_keys = range(0, self.nrows, 3)
        for session in (self.session, follower_session):
            self.write(session, updated_keys, self.new_value, 2)

        # The leader steps down and the follower steps up.
        self.conn.reconfigure('disaggregated=(role="follower")')
        conn_follower.reconfigure('disaggregated=(role="leader")')

        # The step-up must have taken the cache over its limit, as that is the case under test.
        self.assertGreater(
            self.get_stat(wiredtiger.stat.conn.cache_bytes_inuse, conn=conn_follower),
            self.follower_cache_size)

        # Report everything as materialized, including pages written from now on, so that the new
        # leader can evict again and its tables can be read.
        conn_follower.reconfigure(f'disaggregated=(last_materialized_lsn={2**62})')

        for uri in self.uris:
            cursor = follower_session.open_cursor(uri)
            for key in updated_keys:
                self.assertEqual(cursor[key], self.new_value)
            cursor.close()
        conn_follower.close()

if __name__ == '__main__':
    wttest.run()
