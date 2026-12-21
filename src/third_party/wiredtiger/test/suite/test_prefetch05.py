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


import wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from wiredtiger import stat
from wtscenario import make_scenarios

# Startup verification with verify_metadata=true reads whole btrees on an internal session.
prefetch_cfgs = [
    ('default_on', dict(prefetch_cfg='available=true,default=true', prefetched=True)),
    ('default_off', dict(prefetch_cfg='available=true,default=false', prefetched=True)),
    ('unavailable', dict(prefetch_cfg='available=false,default=false', prefetched=False)),
]

# The verify reads the btree itself and the prefetch queue is drained by a background thread
# racing with it, so whether the queued pages are read by prefetch or by the verify is not
# deterministic. Assert on the queueing, which happens synchronously during the startup scan.
def check_startup_prefetch(test):
    if test.prefetched:
        test.assertGreater(test.get_stat(stat.conn.prefetch_attempts), 0)
        test.assertGreater(test.get_stat(stat.conn.prefetch_pages_queued), 0)
    else:
        test.assertEqual(test.get_stat(stat.conn.prefetch_attempts), 0)
        test.assertEqual(test.get_stat(stat.conn.prefetch_pages_read), 0)

class test_prefetch05(wttest.WiredTigerTestCase):
    test_name = __qualname__
    uri = f'table:{test_name}'
    conn_config = 'statistics=(all)'
    scenarios = make_scenarios(prefetch_cfgs)

    def reopen_with_verify(self, config):
        self.reopen_conn(config=f'{config},verify_metadata=true,'
            f'prefetch=({self.prefetch_cfg})')
        self.assertStatGreaterSoon(stat.conn.session_hs_verify_btrees_checked, 0)
        check_startup_prefetch(self)

    def test_startup_hs_verify(self):
        nkeys = 20000
        self.conn.set_timestamp('oldest_timestamp=' + self.timestamp_str(1) +
            ',stable_timestamp=' + self.timestamp_str(1))
        self.session.create(self.uri, 'key_format=S,value_format=S')

        # Two committed versions of each key, so the older one moves into the history store.
        cursor = self.session.open_cursor(self.uri)
        for ts, value in ((10, 'a'), (20, 'b')):
            self.session.begin_transaction()
            for i in range(nkeys):
                cursor[str(i).zfill(8)] = value * 50
            self.session.commit_transaction('commit_timestamp=' + self.timestamp_str(ts))
        cursor.close()
        self.conn.set_timestamp('stable_timestamp=' + self.timestamp_str(20))

        evict_cursor = self.session.open_cursor(self.uri, None, 'debug=(release_evict)')
        self.session.begin_transaction()
        evict_cursor.set_key('00000000')
        evict_cursor.search()
        evict_cursor.reset()
        evict_cursor.close()
        self.session.rollback_transaction()
        self.session.checkpoint()

        self.reopen_with_verify(self.conn_config)

@disagg_test_class
class test_prefetch05_disagg(wttest.WiredTigerTestCase):
    test_name = __qualname__
    disagg_storages = gen_disagg_storages(disagg_only=True)
    roles = [('leader', dict(role='leader')), ('follower', dict(role='follower'))]
    scenarios = make_scenarios(disagg_storages, roles, prefetch_cfgs)

    conn_config = 'statistics=(all),disaggregated=(role="leader")'
    ntables = 60

    def test_startup_metadata_verify(self):
        # Large per-table metadata so the shared metadata table spans many leaf pages.
        for i in range(self.ntables):
            self.session.create(f'layered:{self.test_name}_{i}',
                'key_format=S,value_format=S,block_manager=disagg,app_metadata=' + 'm' * 1000)
        self.session.checkpoint()
        (checkpoint_meta, checkpoint_lsn) = self.disagg_get_checkpoint_install()

        # Step down before closing so WiredTiger skips the shutdown checkpoint.
        self.conn.reconfigure('disaggregated=(role="follower")')
        self.close_conn()

        role_cfg = 'role="leader"'
        if self.role == 'follower':
            role_cfg = f'role="follower",checkpoint_meta="{checkpoint_meta}",checkpoint_lsn={checkpoint_lsn}'
        self.open_conn(config='statistics=(all),verify_metadata=true,'
            f'disaggregated=({role_cfg}),'
            f'prefetch=({self.prefetch_cfg})')
        check_startup_prefetch(self)
