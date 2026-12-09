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
from wtscenario import make_scenarios

# A cursor reset after a leader write and left idle through a step-down and step-up writes data
# that other cursors see.
@disagg_test_class
class test_layered_stepup20(wttest.WiredTigerTestCase):
    uri = f'layered:{__qualname__}'
    base_config = 'precise_checkpoint=true,'
    conn_config = base_config + 'disaggregated=(role="leader")'

    scenarios = make_scenarios(gen_disagg_storages(disagg_only=True), [
        ('commit', dict(prepared=False)),
        ('prepared', dict(prepared=True)),
    ])

    def handoff(self, leader, follower, leader_session, ts):
        leader.set_timestamp('step_down_timestamp=' + self.timestamp_str(ts))
        leader.set_timestamp('stable_timestamp=' + self.timestamp_str(ts))
        leader_session.checkpoint()
        self.disagg_advance_checkpoint(follower, leader)
        leader.reconfigure('disaggregated=(role="follower")')
        follower.reconfigure('disaggregated=(role="leader")')
        follower.set_timestamp('stable_timestamp=' + self.timestamp_str(ts))

    def test_idle_cursor_across_round_trip(self):
        node, session = self.conn, self.session
        other = self.wiredtiger_open('follower', self.extensionsConfig() + ',create,' +
            self.base_config + 'disaggregated=(role="follower")')
        other_session = other.open_session()
        for s in (session, other_session):
            s.create(self.uri, 'key_format=S,value_format=S')

        writer = node.open_session()
        cursor = writer.open_cursor(self.uri)
        with self.transaction(session=writer, commit_timestamp=10):
            cursor['k1'] = 'v1'
        cursor.reset()

        # Step down and back up without using the cursor.
        self.handoff(node, other, session, 20)
        self.handoff(other, node, other_session, 30)

        writer.begin_transaction()
        cursor['k2'] = 'v2'
        if self.prepared:
            writer.prepare_transaction('prepare_timestamp=' + self.timestamp_str(40))
        else:
            writer.commit_transaction('commit_timestamp=' + self.timestamp_str(40))

        reader = session.open_cursor(self.uri)
        reader.set_key('k2')
        if self.prepared:
            self.assertRaisesException(wiredtiger.WiredTigerError, lambda: reader.search(),
                exceptionString='/conflict with a prepared update/')
            writer.rollback_transaction()
        else:
            self.assertEqual(reader.search(), 0)
            self.assertEqual(reader.get_value(), 'v2')
        reader.close()
        cursor.close()
        writer.close()
        other.close()

        # Leave a clean tree for verification at teardown.
        node.set_timestamp('stable_timestamp=' + self.timestamp_str(40))
        session.checkpoint()

if __name__ == '__main__':
    wttest.run()
