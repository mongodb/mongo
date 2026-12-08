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
from helper_layered_stepdown import LayeredStepdownMixin
from wtscenario import make_scenarios

# test_layered_async_stepdown27.py
#    A write after the step-down timestamp is set conflicts with an uncommitted write from a
#    transaction that began earlier, whatever the cursor's overwrite setting and the write mirroring
#    mode. The earlier transaction is the only writer that can hold an invisible update on stable.
@disagg_test_class
class test_layered_async_stepdown27(LayeredStepdownMixin, wttest.WiredTigerTestCase):
    test_name = __qualname__
    conn_base_config = \
        'statistics=(all),statistics_log=(wait=1,json=true,on_close=true),precise_checkpoint=true,'
    write_modes = [
        ('mirrored', dict(write_mirroring=True)),
        ('ingest_only', dict(write_mirroring=False)),
    ]
    overwrite_modes = [
        ('overwrite', dict(overwrite=True)),
        ('no_overwrite', dict(overwrite=False)),
    ]
    def conn_config(self):
        return self.conn_base_config + \
            f'disaggregated=(stepdown_write_mirroring={str(self.write_mirroring).lower()},role="leader")'

    disagg_storages = gen_disagg_storages(disagg_only=True)
    scenarios = make_scenarios(disagg_storages, write_modes, overwrite_modes)

    uri = f'layered:{test_name}'

    # Run write on a newer transaction's cursor while an older transaction holds an uncommitted
    # write on the key, which only exists on stable. The write must conflict, and must succeed once
    # the older transaction is gone.
    def check_conflict(self, older_write, write):
        self.set_global_ts(1, 1)
        self.session.create(self.uri, 'key_format=S,value_format=S')
        self.write_at(self.uri, {'k': 'base'}, 10)

        older = self.conn.open_session()
        older_cursor = older.open_cursor(self.uri, None, None)
        older.begin_transaction()
        older_write(older_cursor)

        self.set_step_down_ts(20)

        config = 'overwrite=' + str(self.overwrite).lower()
        cursor = self.session.open_cursor(self.uri, None, config)
        self.session.begin_transaction()
        self.expect_conflict_rollback(lambda: write(cursor))
        self.session.rollback_transaction()
        self.assertEqual(self.read_keys_at(self.ingest_uri(self.uri), 40), set())

        older.rollback_transaction()
        older.close()

        self.session.begin_transaction()
        write(cursor)
        self.session.commit_transaction('commit_timestamp=' + self.timestamp_str(30))
        cursor.close()
        self.complete_step_down(20)

    def test_insert_conflict(self):
        def older_write(c):
            c['new'] = 'older'
        def write(c):
            c.set_key('new')
            c.set_value('newer')
            c.insert()
        self.check_conflict(older_write, write)

    def test_update_conflict(self):
        def older_write(c):
            c['k'] = 'older'
        def write(c):
            c.set_key('k')
            c.set_value('newer')
            c.update()
        self.check_conflict(older_write, write)

    def test_modify_conflict(self):
        def older_write(c):
            c['k'] = 'older'
        def write(c):
            c.set_key('k')
            c.modify([wiredtiger.Modify('new', 0, 3)])
        self.check_conflict(older_write, write)

    # FIXME-WT-18975: Add test cases for blind remove under the step-down timestamp.
    def test_remove_conflict(self):
        def older_write(c):
            c['k'] = 'older'
        def write(c):
            c.set_key('k')
            c.remove()
        self.check_conflict(older_write, write)
