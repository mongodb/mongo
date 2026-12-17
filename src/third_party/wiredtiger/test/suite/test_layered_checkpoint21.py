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

import wiredtiger, wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from wtscenario import make_scenarios

# A follower that skips a checkpoint must keep the ingest content that a reader of an older
# checkpoint still depends on.
@disagg_test_class
class test_layered_checkpoint21(wttest.WiredTigerTestCase):
    uri = 'layered:test_layered_checkpoint21'
    conn_config = 'disaggregated=(role="leader")'
    scenarios = make_scenarios(gen_disagg_storages(disagg_only=True), [
        ('search', dict(modify=False)),
        ('modify', dict(modify=True)),
    ])
    ts = 10

    def put(self, key, value, sessions):
        self.ts += 1
        for session in sessions:
            cursor = session.open_cursor(self.uri)
            with self.transaction(session=session, commit_timestamp=self.ts):
                cursor[key] = value
            cursor.close()

    def checkpoint(self):
        self.ts += 1
        self.conn.set_timestamp(f'stable_timestamp={self.timestamp_str(self.ts)}')
        self.session.checkpoint()
        self.disagg_advance_checkpoint(self.conn_follow)

    def evict(self, key):
        session = self.conn_follow.open_session('debug=(release_evict_page=true)')
        cursor = session.open_cursor(self.uri)
        cursor.set_key(key)
        cursor.search()
        cursor.reset()
        session.close()

    def test_skipping_checkpoint_preserves_transaction_visibility(self):
        # The follower starts on checkpoint 1, which holds a single key.
        self.session.create(self.uri, 'key_format=S,value_format=S,block_manager=disagg')
        self.put('old', 'v1', [self.session])
        self.conn_follow = self.wiredtiger_open('follower', self.extensionsConfig() +
            ',create,statistics=(all),disaggregated=(role="follower")')
        follower = self.conn_follow.open_session()
        self.checkpoint()

        # An open snapshot defers the adoption of checkpoints 2 and 3.
        blocker = self.conn_follow.open_session()
        blocker.begin_transaction()
        self.put('new', 'v2', [self.session, follower])
        self.checkpoint()
        self.put('other', 'v3', [self.session, follower])
        self.checkpoint()

        # This snapshot covers both checkpoints but reads checkpoint 1 plus ingest.
        follower.begin_transaction()
        reader = follower.open_cursor(self.uri)
        self.assertEqual(reader['old'], 'v1')
        self.assertEqual(reader['new'], 'v2')
        reader.reset()

        # Ending the first snapshot lets the follower go straight to checkpoint 3.
        blocker.close()
        self.disagg_wait_for_adoption(self.conn_follow)
        self.evict('new')

        # The transaction still sees the key it read before the pickup, and can modify it.
        if self.modify:
            reader.set_key('new')
            self.assertEqual(reader.modify([wiredtiger.Modify('V', 0, 1)]), 0)
            self.assertEqual(reader['new'], 'V2')
        else:
            self.assertEqual(reader['new'], 'v2')
        follower.rollback_transaction()
