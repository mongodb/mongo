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
import os, shutil, wiredtiger, wttest

# Test that page_delta.delta_pct accepts values up to 100 and rejects anything larger.
class test_layered_delta19(wttest.WiredTigerTestCase):

    def delta_config(self, pct):
        return f'page_delta=(delta_pct={pct})'

    def test_reconfigure_accepts_in_range(self):
        for pct in (1, 20, 100):
            self.conn.reconfigure(self.delta_config(pct))

    def test_reconfigure_rejects_out_of_range(self):
        for pct in (0, 101, 1000):
            self.assertRaisesWithMessage(wiredtiger.WiredTigerError,
                lambda: self.conn.reconfigure(self.delta_config(pct)), '/Invalid argument/')

    def open_other(self, pct):
        os.mkdir('other')
        try:
            wiredtiger.wiredtiger_open('other', 'create,' + self.delta_config(pct)).close()
        finally:
            shutil.rmtree('other')

    def test_open_accepts_in_range(self):
        for pct in (1, 20, 100):
            self.open_other(pct)

    def test_open_rejects_out_of_range(self):
        for pct in (0, 101, 1000):
            self.assertRaisesWithMessage(wiredtiger.WiredTigerError,
                lambda: self.open_other(pct), '/Invalid argument/')
