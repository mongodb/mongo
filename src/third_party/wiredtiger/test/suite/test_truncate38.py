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

import wttest
from wiredtiger import stat

# test_truncate38.py
# A truncate that fast-deletes every child of an internal page marks that page to be evicted soon.
# If a deleted child is read back into memory before the page is evicted, the page can no longer
# be evicted. Searches through it must not keep attempting a forced eviction that cannot succeed.
class test_truncate38(wttest.WiredTigerTestCase):
    conn_config = 'cache_size=1GB,statistics=(fast)'
    uri = 'table:truncate38'

    nrows = 200000
    nsearches = 20000
    # One new key for roughly every leaf page in the truncated range.
    step = 100
    value = 'x' * 500

    def test_truncate38(self):
        self.session.create(self.uri,
            'key_format=q,value_format=S,internal_page_max=4KB,leaf_page_max=32KB')

        # Fill the table with even keys and reopen, so every page below the root is on disk.
        cursor = self.session.open_cursor(self.uri)
        for i in range(1, self.nrows + 1):
            cursor[2 * i] = self.value
        cursor.close()
        self.session.checkpoint()
        self.reopen_conn()

        # Truncate the middle of the table. Internal pages wholly inside the range end up with
        # every child deleted.
        first = 2 * (self.nrows // 10)
        last = 2 * (self.nrows - self.nrows // 10)
        start = self.session.open_cursor(self.uri)
        stop = self.session.open_cursor(self.uri)
        start.set_key(first)
        stop.set_key(last)
        self.session.truncate(None, start, stop, None)
        start.close()
        stop.close()

        # Insert odd keys into the truncated range, bringing deleted children back into memory.
        keys = range(self.nrows // 5 + 1, 2 * self.nrows - self.nrows // 5, self.step)
        cursor = self.session.open_cursor(self.uri)
        for key in keys:
            cursor[key] = self.value

        force_fail = self.get_stat(stat.conn.eviction_force_fail)
        active_children = self.get_stat(
            stat.conn.eviction_fail_active_children_on_an_internal_page)
        for i in range(self.nsearches):
            cursor.set_key(keys[(i * 7919) % len(keys)])
            self.assertEqual(cursor.search(), 0)
            cursor.reset()
        cursor.close()
        force_fail = self.get_stat(stat.conn.eviction_force_fail) - force_fail
        active_children = self.get_stat(
            stat.conn.eviction_fail_active_children_on_an_internal_page) - active_children
        self.pr('searches {} failed forced evictions {} active children failures {}'.format(
            self.nsearches, force_fail, active_children))

        # Allow each affected internal page a few failures, not one for almost every search.
        self.assertLess(force_fail, self.nsearches // 100)

if __name__ == '__main__':
    wttest.run()
