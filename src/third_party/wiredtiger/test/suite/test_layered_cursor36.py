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

# A cursor removes a key, another cursor in the same transaction reinserts it, and the first cursor
# removes it again without repositioning. The key is gone after commit.
@disagg_test_class
class test_layered_cursor36(wttest.WiredTigerTestCase):
    test_name = __qualname__
    uri = 'layered:' + test_name
    table_config = 'key_format=S,value_format=S'
    conn_base_config = ',create,statistics=(all),'

    disagg_storages = gen_disagg_storages(disagg_only=True)
    remove_configs = [
        ('default', dict(remove_config=None)),
        ('blind_remove', dict(remove_config='blind_remove=true')),
    ]
    scenarios = make_scenarios(disagg_storages, remove_configs)

    def conn_config(self):
        return self.extensionsConfig() + self.conn_base_config + 'disaggregated=(role="leader")'

    def setUp(self):
        super().setUp()
        self.session.create(self.uri, self.table_config)
        self.session.checkpoint()

        self.conn_follow = self.wiredtiger_open('follower',
            self.extensionsConfig() + self.conn_base_config + 'disaggregated=(role="follower")')
        self.session_follow = self.conn_follow.open_session('')
        self.session_follow.create(self.uri, self.table_config)
        self.disagg_advance_checkpoint_and_wait(self.conn_follow)

        cursor = self.session_follow.open_cursor(self.uri)
        with self.transaction(session=self.session_follow, commit_timestamp=20):
            cursor['key'] = 'value'
        cursor.close()

    def test_remove_after_reinsert_by_other_cursor(self):
        remover = self.session_follow.open_cursor(self.uri, None, self.remove_config)
        writer = self.session_follow.open_cursor(self.uri)
        self.session_follow.begin_transaction()
        remover.set_key('key')
        self.assertEqual(remover.search(), 0)
        self.assertEqual(remover.remove(), 0)
        writer['key'] = 'reinserted_value'
        self.assertEqual(remover.remove(), 0)
        self.session_follow.commit_transaction('commit_timestamp=' + self.timestamp_str(30))
        remover.close()
        writer.close()

        cursor = self.session_follow.open_cursor(self.uri)
        cursor.set_key('key')
        self.assertEqual(cursor.search(), wiredtiger.WT_NOTFOUND)
        cursor.close()
