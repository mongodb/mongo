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
from itertools import product
from helper import WiredTigerCursor, statistic_uri

# Test the cursor-level prefetch=(enabled) setting.
#
# Keep the connection default off: with default=true, internal sessions also pre-fetch and bump
# the connection-wide counters, breaking the == 0 checks.

class test_prefetch04(wttest.WiredTigerTestCase):
    conn_config = 'statistics=(all),cache_size=2GB,prefetch=(available=true,default=false)'
    ENABLED, DISABLED = 'prefetch=(enabled=true)', 'prefetch=(enabled=false)'

    def stat(self, key):
        with WiredTigerCursor(self.session, statistic_uri()) as c:
            return c[key][2]

    def populate(self, uri, colgroups=False):
        cfg = 'allocation_size=512,leaf_page_max=512,key_format=i,'
        if colgroups:
            self.session.create(uri, cfg + 'value_format=ii,columns=(k,v1,v2),colgroups=(c1,c2)')
            name = uri.split(':')[1]
            self.session.create(f'colgroup:{name}:c1', 'columns=(v1)')
            self.session.create(f'colgroup:{name}:c2', 'columns=(v2)')
        else:
            self.session.create(uri, cfg + 'value_format=i')
        c = self.session.open_cursor(uri)
        self.session.begin_transaction()
        for i in range(1, 10001):
            c[i] = (1, 2) if colgroups else 1
        self.session.commit_transaction()
        c.close()
        self.session.checkpoint()

    # Scan the whole table, returning the change in pre-fetch attempts and pages queued.
    def scan(self, session, uri, cursor_cfg, backward=False):
        attempts_before = self.stat(wiredtiger.stat.conn.prefetch_attempts)
        queued_before = self.stat(wiredtiger.stat.conn.prefetch_pages_queued)

        c = session.open_cursor(uri, None, cursor_cfg)
        step = c.prev if backward else c.next
        while step() == 0:
            pass
        c.close()

        return (self.stat(wiredtiger.stat.conn.prefetch_attempts) - attempts_before,
            self.stat(wiredtiger.stat.conn.prefetch_pages_queued) - queued_before)

    # The cursor's setting wins over the session's; an unset cursor inherits the session's.
    def test_precedence(self):
        uri = 'file:precedence'
        self.populate(uri)
        # Every combination of session setting, cursor setting and scan direction.
        for session_on, cursor_cfg, backward in product(
                (False, True), (None, self.ENABLED, self.DISABLED), (False, True)):
            # Reopen for a cold cache, so the scan reads from disk and can queue pages.
            self.reopen_conn('.', self.conn_config)
            session = self.conn.open_session(self.ENABLED if session_on else None)
            attempts, queued = self.scan(session, uri, cursor_cfg, backward)
            session.close()

            expect = session_on if cursor_cfg is None else cursor_cfg == self.ENABLED
            msg = f'session_on={session_on}, cursor={cursor_cfg}, backward={backward}'
            if expect:
                self.assertGreater(queued, 0, msg)
            else:
                self.assertEqual(attempts, 0, msg)

    # A cached cursor re-parses its setting on reuse. Each step reuses the cursor the previous
    # step cached (populate caches the first), so a leaked enabled setting fails step 2 and a
    # leaked disabled setting fails step 4.
    def test_reuse(self):
        # (session on, cursor config, expect pre-fetch)
        steps = [(False, self.ENABLED, True), (False, None, False),
                 (True, self.DISABLED, False), (True, None, True)]
        tables = [
            ('file:reuse', False),
            ('table:reuse', False),
            ('table:reuse_cg', True),  # Column groups: never cached, so every open is fresh.
        ]
        for uri, colgroups in tables:
            self.populate(uri, colgroups)
            for session_on, cursor_cfg, expect in steps:
                self.session.reconfigure(self.ENABLED if session_on else self.DISABLED)
                reopens = self.stat(wiredtiger.stat.conn.cursor_reopen)
                attempts, _ = self.scan(self.session, uri, cursor_cfg)

                msg = f'{uri}: session_on={session_on}, cursor={cursor_cfg}'
                if not colgroups:
                    self.assertGreater(self.stat(wiredtiger.stat.conn.cursor_reopen), reopens,
                        f'{msg}: cursor not reused from the cache')
                if expect:
                    self.assertGreater(attempts, 0, msg)
                else:
                    self.assertEqual(attempts, 0, msg)

    def assert_einval(self, fn, level):
        self.assertRaisesWithMessage(wiredtiger.WiredTigerError, fn,
            f'/pre-fetching cannot be enabled for the {level}/')

    # Enabling pre-fetch fails when it is unavailable, both at a fresh open and through the
    # cursor cache. A table URI also covers the layered path in disagg builds.
    def test_unavailable(self):
        uri = 'table:unavailable'
        self.reopen_conn('.', 'prefetch=(available=false,default=false)')
        self.assert_einval(lambda: self.conn.open_session(self.ENABLED), 'session')
        self.session.create(uri, 'key_format=i')

        self.assert_einval(lambda: self.session.open_cursor(uri, None, self.ENABLED), 'cursor')  # Fresh open.
        self.session.open_cursor(uri, None, self.DISABLED).close()   # Always allowed.
        self.session.open_cursor(uri, None, 'prefetch=(enabled=0)').close()   # Boolean form.
        self.session.open_cursor(uri).close()                   # Caches the cursor.
        self.assert_einval(lambda: self.session.open_cursor(uri, None, self.ENABLED), 'cursor')  # Cache reuse.

        # The cached cursor must still be usable, not leaked or half-initialised.
        c = self.session.open_cursor(uri)
        self.assertEqual(c.next(), wiredtiger.WT_NOTFOUND)
        c.close()

    # Point lookups that hit cache on another cursor in the same session must not stop a scan of an
    # uncached table from pre-fetching, in either direction.
    def test_interference(self):
        cold, hot = 'file:cold', 'file:hot'
        self.populate(cold)
        self.populate(hot)

        for backward in (False, True):
            # Reopen to empty the cache, then warm only the lookup table, so every lookup is a cache
            # hit while the scan reads from disk.
            self.reopen_conn('.', self.conn_config)
            session = self.conn.open_session()
            self.scan(session, hot, None)
            queued_before = self.stat(wiredtiger.stat.conn.prefetch_pages_queued)

            scan_c = session.open_cursor(cold, None, self.ENABLED)
            hot_c = session.open_cursor(hot)
            step = scan_c.prev if backward else scan_c.next
            while step() == 0:
                hot_c.set_key(1)
                self.assertEqual(hot_c.search(), 0)
                hot_c.reset()
            scan_c.close()
            hot_c.close()
            session.close()

            self.assertStatGreaterSoon(wiredtiger.stat.conn.prefetch_pages_queued, queued_before,
                msg=f'lookups starved the scan of pre-fetching, backward={backward}')

    # Two pre-fetching scans alternating on one session must each remember the parent page they
    # last queued from, so they skip queueing its children again.
    def test_interference_throttle(self):
        left, right = 'file:left', 'file:right'
        self.populate(left)
        self.populate(right)
        self.reopen_conn('.', self.conn_config)

        session = self.conn.open_session()
        left_c = session.open_cursor(left, None, self.ENABLED)
        right_c = session.open_cursor(right, None, self.ENABLED)
        skipped_before = self.stat(wiredtiger.stat.conn.prefetch_skipped_same_ref)
        while left_c.next() == 0 and right_c.next() == 0:
            pass
        left_c.close()
        right_c.close()
        session.close()

        self.assertStatGreaterSoon(wiredtiger.stat.conn.prefetch_skipped_same_ref, skipped_before,
            msg='alternating scans never hit the same-parent skip')
