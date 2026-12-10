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


from contextlib import closing
import wiredtiger, wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from wtscenario import make_scenarios

# A positioned follower walk that crosses a transaction boundary sees a commit or prepare made in
# between, even when it lands between keys the walk has already passed through.
@disagg_test_class
class test_layered_cursor37(wttest.WiredTigerTestCase):
    conn_config = 'disaggregated=(role="leader")'
    uri = 'layered:test_layered_cursor37'

    disagg_storages = gen_disagg_storages(disagg_only=True)
    directions = [
        ('forward', dict(forward=True, visited=[100, 300, 340], inserted=345)),
        ('backward', dict(forward=False, visited=[600, 400, 360], inserted=355)),
    ]
    resolutions = [
        ('commit', dict(prepare=False)),
        ('prepare', dict(prepare=True)),
    ]
    scenarios = make_scenarios(disagg_storages, directions, resolutions)

    def write(self, session, keys, ts):
        with closing(session.open_cursor(self.uri)) as cursor:
            with self.transaction(session=session, commit_timestamp=ts):
                for key in keys:
                    cursor[key] = 'value'

    # The intervening transaction either commits an insert or prepares a remove.
    def intervene(self, session):
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction()
            if self.prepare:
                cursor.set_key(350)
                self.assertEqual(cursor.remove(), 0)
                session.prepare_transaction('prepare_timestamp=' + self.timestamp_str(30) +
                                            ',prepared_id=' + self.prepared_id_str(1))
            else:
                cursor[self.inserted] = 'value'
                session.commit_transaction('commit_timestamp=' + self.timestamp_str(30))

    def test_new_snapshot_after_positioned_walk(self):
        conn_follow = self.wiredtiger_open('follower', self.extensionsConfig() +
                                           ',create,statistics=(all),disaggregated=(role="follower")')
        session_follow = conn_follow.open_session()
        for session in (self.session, session_follow):
            session.create(self.uri, 'key_format=i,value_format=S')
        self.write(self.session, [300, 340, 350, 360, 400], 10)
        self.conn.set_timestamp('stable_timestamp=' + self.timestamp_str(10))
        self.session.checkpoint()
        self.disagg_advance_checkpoint(conn_follow)
        self.write(session_follow, [100, 600], 20)

        other_session = conn_follow.open_session()
        with closing(session_follow.open_cursor(self.uri)) as cursor:
            step = cursor.next if self.forward else cursor.prev
            session_follow.begin_transaction()
            for key in self.visited:
                self.assertEqual(step(), 0)
                self.assertEqual(cursor.get_key(), key)

            # A read-only commit leaves the cursor positioned, and the next step builds a new
            # snapshot that must see the intervening transaction.
            session_follow.commit_transaction()
            self.intervene(other_session)
            if self.prepare:
                self.assertRaisesException(wiredtiger.WiredTigerError, step,
                                           '/conflict with a prepared update/')
                other_session.rollback_transaction()
            else:
                self.assertEqual(step(), 0)
                self.assertEqual(cursor.get_key(), self.inserted)
            self.assertEqual(step(), 0)
            self.assertEqual(cursor.get_key(), 350)
