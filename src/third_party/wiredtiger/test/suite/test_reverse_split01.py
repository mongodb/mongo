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

import os, signal, time, wiredtiger, wttest
from suite_subprocess import suite_subprocess

# A reverse split that fails after eviction has discarded the emptied page must end in the eviction
# panic, without first touching the discarded page.
class test_reverse_split01(wttest.WiredTigerTestCase, suite_subprocess):
    conn_config = ('timing_stress_for_test=[failpoint_reverse_split_alloc],' +
        'debug_mode=(timing_stress_force=true)')
    uri = 'file:test_reverse_split01'
    nrows = 10000
    nremoved = 4000
    timeout = 60

    def key(self, i):
        return '%010d' % i

    def subprocess_reverse_split_failure(self):
        self.session.create(self.uri,
            'key_format=S,value_format=S,leaf_page_max=4KB,internal_page_max=64KB')
        c = self.session.open_cursor(self.uri)
        for i in range(self.nrows):
            c[self.key(i)] = 'v' * 100
        c.close()

        # Start from an on-disk tree with a single internal page above the leaves.
        self.session.checkpoint()
        self.reopen_conn()

        c = self.session.open_cursor(self.uri)
        for i in range(self.nremoved):
            c.set_key(self.key(i))
            self.assertEqual(c.remove(), 0)
        c.close()
        self.session.checkpoint()

        # Evict the emptied leaves until their parent has enough deleted children to attempt a
        # reverse split, which the failpoint fails.
        evict = self.session.open_cursor(self.uri, None, 'debug=(release_evict=true)')
        deadline = time.time() + self.timeout
        i = 0
        while time.time() < deadline:
            evict.set_key(self.key(i))
            evict.search()  # Expect abort.
            i = (i + 5) % self.nremoved
        self.fail('no reverse split failed before the deadline')

    def test_reverse_split_failure(self):
        if not wiredtiger.diagnostic_build():
            self.skipTest('requires a diagnostic build, where a panic aborts')

        rc, home = self.run_subprocess_function('SUBPROCESS',
            f'{__name__}.{self.__class__.__name__}.subprocess_reverse_split_failure', silent=True)
        self.assert_crashed(rc, signal.SIGABRT)
        with open(os.path.join(home, 'stderr.txt')) as err:
            self.assertIn('eviction failed when only EBUSY is allowed', err.read())

if __name__ == '__main__':
    wttest.run()
