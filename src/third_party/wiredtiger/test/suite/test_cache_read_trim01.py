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
from wtscenario import make_scenarios

# [TEST_TAGS]
# statistics
# [END_TAGS]

# Small uncompressed pages stored in larger file blocks are copied into right-sized buffers when
# they are read.
@wttest.skip_for_hook("disagg", "disaggregated reads size their own page buffers")
class test_cache_read_trim01(wttest.WiredTigerTestCase):
    uri = 'table:test_cache_read_trim01'
    value_size = 100
    key_fmt = '%010d'
    nrows = 300000

    # Keep one row in every keep_every. Removing the rest and checkpointing leaves leaf pages
    # that are mostly empty but are still written to blocks of at least the allocation size. The
    # dense scenario keeps every row so that pages mostly fill their blocks.
    scenarios = make_scenarios([
        ('sparse_32k', dict(alloc=32768, keep_every=10, mmap=False)),
        ('sparse_128k', dict(alloc=131072, keep_every=20, mmap=False)),
        ('dense', dict(alloc=4096, keep_every=1, mmap=False)),
        ('sparse_32k_mmap', dict(alloc=32768, keep_every=10, mmap=True)),
    ])

    def conn_config(self):
        return 'statistics=(all),cache_size=1GB,mmap=false'

    def stat(self, key):
        c = self.session.open_cursor('statistics:', None, None)
        val = c[key][2]
        c.close()
        return val

    def value(self, i):
        return chr(ord('a') + i % 26) * self.value_size

    def populate(self):
        cfg = 'key_format=S,value_format=S,allocation_size=%d,leaf_page_max=%d,' \
              'internal_page_max=%d' % (self.alloc, self.alloc, self.alloc)
        self.session.create(self.uri, cfg)
        c = self.session.open_cursor(self.uri)
        for i in range(self.nrows):
            c[self.key_fmt % i] = self.value(i)
        self.session.checkpoint()
        for i in range(self.nrows):
            if i % self.keep_every != 0:
                c.set_key(self.key_fmt % i)
                self.assertEqual(c.remove(), 0)
        c.close()
        self.session.checkpoint()

    def read_all(self):
        c = self.session.open_cursor(self.uri)
        n = 0
        for k, v in c:
            i = n * self.keep_every
            self.assertEqual(k, self.key_fmt % i)
            self.assertEqual(v, self.value(i))
            n += 1
        c.close()
        self.assertEqual(n, self.nrows // self.keep_every)

    def test_read_trim(self):
        self.populate()

        # Reopen so that every page is read back from disk into the cache. Only a read-only
        # connection serves reads from a memory mapping.
        if self.mmap:
            self.reopen_conn(config='statistics=(all),cache_size=1GB,mmap=true,readonly=true')
        else:
            self.reopen_conn()
        self.read_all()

        trimmed = self.stat(wiredtiger.stat.conn.cache_read_trimmed)
        released = self.stat(wiredtiger.stat.conn.cache_read_trimmed_bytes)
        # The connection statistics aggregate the table's, so read the leaf page count from the
        # table itself.
        c = self.session.open_cursor('statistics:' + self.uri, None, None)
        leaf_pages = c[wiredtiger.stat.dsrc.btree_row_leaf][2]
        c.close()
        image = self.stat(wiredtiger.stat.conn.cache_bytes_image)
        self.pr('trimmed=%d released=%d leaf_pages=%d image=%d' %
                (trimmed, released, leaf_pages, image))

        if self.mmap:
            # Some platforms cannot memory map data files, so there is nothing to check there.
            mapped = self.stat(wiredtiger.stat.conn.block_map_read)
            if mapped == 0:
                self.skipTest('reads are not served from a memory mapping on this platform')
            # Mapped reads have no buffer to trim.
            self.assertEqual(trimmed, 0)
            return
        if self.keep_every == 1:
            # Pages mostly fill their blocks, so most are left alone.
            self.assertLess(trimmed, leaf_pages // 2)
            return

        # Nearly every leaf page is far smaller than its block, so nearly every one is trimmed.
        # The bytes released are the unused part of those blocks.
        self.assertGreater(trimmed, leaf_pages * 9 // 10)
        self.assertGreater(released, trimmed * (self.alloc // 2))

        # The cache is charged the page size, which is also the size of what is now held.
        raw_data = (self.nrows // self.keep_every) * (len(self.key_fmt % 0) + self.value_size)
        self.assertGreater(image, raw_data)
        self.assertLess(image, 2 * raw_data)
