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

# A positioned follower walk sees a commit or prepare across a transaction boundary, and
# the result of resolving a prepared write within the same ignore_prepare transaction.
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
        ('commit', dict(resolution='commit', reader_config=None, exhausted=False)),
        ('prepare', dict(resolution='prepare', reader_config=None, exhausted=False)),
        ('prepared_commit',
         dict(resolution='prepared_commit', reader_config='ignore_prepare=true', exhausted=False)),
        ('prepared_commit_force',
         dict(resolution='prepared_commit', reader_config='ignore_prepare=force', exhausted=False)),
        ('prepared_commit_exhausted',
         dict(resolution='prepared_commit', reader_config='ignore_prepare=true', exhausted=True)),
        ('prepared_update_commit',
         dict(resolution='prepared_update_commit', reader_config='ignore_prepare=true',
              exhausted=False)),
        ('prepared_update_rollback',
         dict(resolution='prepared_update_rollback', reader_config='ignore_prepare=true',
              exhausted=False)),
    ]
    scenarios = make_scenarios(disagg_storages, directions, resolutions)

    def write(self, session, keys, ts):
        with closing(session.open_cursor(self.uri)) as cursor:
            with self.transaction(session=session, commit_timestamp=ts):
                for key in keys:
                    cursor[key] = 'value'

    def intervene(self, session):
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction()
            if self.resolution == 'prepare':
                cursor.set_key(350)
                self.assertEqual(cursor.remove(), 0)
            elif self.resolution in ('prepared_update_commit', 'prepared_update_rollback'):
                cursor.set_key(350)
                cursor.set_value('updated')
                self.assertEqual(cursor.update(), 0)
            else:
                cursor[self.inserted] = 'value'
        if self.resolution == 'commit':
            session.commit_transaction('commit_timestamp=' + self.timestamp_str(30))
        else:
            session.prepare_transaction('prepare_timestamp=' + self.timestamp_str(30) +
                                        ',prepared_id=' + self.prepared_id_str(1))

    def test_positioned_walk_after_visibility_change(self):
        conn_follow = self.wiredtiger_open('follower', self.extensionsConfig() +
                                           ',create,statistics=(all),disaggregated=(role="follower")')
        session_follow = conn_follow.open_session()
        for session in (self.session, session_follow):
            session.create(self.uri, 'key_format=i,value_format=S')
        self.write(self.session, [300, 340, 350, 360, 400], 10)
        self.conn.set_timestamp('stable_timestamp=' + self.timestamp_str(10))
        self.session.checkpoint()
        self.disagg_advance_checkpoint_and_wait(conn_follow)
        self.write(session_follow, [self.visited[0]] if self.exhausted else [100, 600], 20)

        other_session = conn_follow.open_session()
        if self.reader_config is not None:
            self.intervene(other_session)
        with closing(session_follow.open_cursor(self.uri)) as cursor:
            step = cursor.next if self.forward else cursor.prev
            session_follow.begin_transaction(self.reader_config)
            for key in self.visited:
                self.assertEqual(step(), 0)
                self.assertEqual(cursor.get_key(), key)

            if self.resolution == 'prepared_update_rollback':
                other_session.rollback_transaction()
            elif self.reader_config is not None:
                other_session.commit_transaction('commit_timestamp=' + self.timestamp_str(30) +
                                                 ',durable_timestamp=' + self.timestamp_str(30))
            else:
                # A read-only commit leaves the cursor positioned for the next transaction.
                session_follow.commit_transaction()
                self.intervene(other_session)
            if self.resolution == 'prepare':
                self.assertRaisesException(wiredtiger.WiredTigerError, step,
                                           '/conflict with a prepared update/')
                other_session.rollback_transaction()
            elif self.resolution in ('commit', 'prepared_commit'):
                self.assertEqual(step(), 0)
                self.assertEqual(cursor.get_key(), self.inserted)
            self.assertEqual(step(), 0)
            self.assertEqual(cursor.get_key(), 350)
            self.assertEqual(cursor.get_value(),
                             'updated' if self.resolution == 'prepared_update_commit' else 'value')
            if self.reader_config is not None:
                session_follow.rollback_transaction()
