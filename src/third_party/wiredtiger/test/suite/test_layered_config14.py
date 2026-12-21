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

import wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from wtscenario import make_scenarios

# Start without local files.
@disagg_test_class
class test_layered_config14(wttest.WiredTigerTestCase):
    test_name = __qualname__
    nitems = 500

    conn_config = 'log=(enabled=true),statistics=(all),statistics_log=(wait=1,json=true,on_close=true),' \
                + 'disaggregated=(role="follower"),'

    create_session_config = 'key_format=S,value_format=S'

    layered_uris = [f"table:{test_name}a", f"layered:{test_name}b"]
    file_uris = [f"file:{test_name}c"]
    table_uris = [f"table:{test_name}d"]
    all_uris = layered_uris + file_uris + table_uris
    ingest_uris = [f"file:{test_name}a.wt_ingest", f"file:{test_name}b.wt_ingest"]
    with_ingest_uris = all_uris + ingest_uris

    update_uris = [table_uris[0]] + ([layered_uris[0]] if len(layered_uris) > 0 else [])
    same_uris = list(set(all_uris) - set(update_uris))

    disagg_storages = gen_disagg_storages(disagg_only = True)
    scenarios = make_scenarios(disagg_storages)

    # Ensure that the metadata cursor has all the expected URIs.
    def check_metadata_cursor(self, expect_contains, expect_missing = []):
        cursor = self.session.open_cursor('metadata:', None, None)
        metadata = {}
        while cursor.next() == 0:
            metadata[cursor.get_key()] = cursor.get_value()
        for uri in expect_contains:
            self.assertTrue(uri in metadata)
            if uri.endswith("wt_ingest") or uri.endswith("wt_stable") or uri in self.file_uris:
                self.assertTrue("log=(enabled=false)" in metadata[uri])
            if uri.endswith("wt_stable"):
                self.assertTrue("block_manager=disagg" in metadata[uri])
        for uri in expect_missing:
            self.assertFalse(uri in metadata)
        cursor.close()

    # Ensure that the shared metadata has all the expected URIs.
    def check_shared_metadata(self, expect_contains, expect_missing = []):
        debug_session = self.conn.open_session('debug=(allow_internal_access=true)')
        cursor = debug_session.open_cursor('file:WiredTigerShared.wt_stable', None, None)
        metadata = {}
        while cursor.next() == 0:
            metadata[cursor.get_key()] = cursor.get_value()
        for uri in expect_contains:
            self.assertTrue(uri in metadata)
        for uri in expect_missing:
            self.assertFalse(uri in metadata)
        cursor.close()
        debug_session.close()

    # Test starting without local files.
    def test_layered_config14(self):
        # The node started as a follower, so step it up as the leader
        self.conn.reconfigure('disaggregated=(role="leader")')

        # Create tables
        for uri in self.all_uris:
            cfg = self.create_session_config
            if not uri.startswith('layered'):
                if uri in self.layered_uris:
                    cfg += ',block_manager=disagg,type=layered'
                else:
                    cfg += ',block_manager=disagg,log=(enabled=false)'
            self.session.create(uri, cfg)

        # Put data to tables
        value_prefix = 'aaa'
        self.session.begin_transaction()
        for uri in self.all_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                cursor[str(i)] = value_prefix + str(i)
            cursor.close()
        self.session.commit_transaction("commit_timestamp=" + self.timestamp_str(1))

        self.conn.set_timestamp("stable_timestamp=" + self.timestamp_str(1))
        self.session.checkpoint()
        (checkpoint_meta, checkpoint_lsn) = self.disagg_get_checkpoint_install()

        # Ensure that the shared metadata table has all the expected URIs
        self.check_shared_metadata(self.all_uris)

        #
        # ------------------------------ Restart 1 ------------------------------
        #

        # Step down to ensure that there are no more checkpoints
        self.conn.reconfigure(f'disaggregated=(role=follower)')

        # Reopen the connection
        self.restart_without_local_files(pickup_checkpoint=False)

        # There should be no shared URIs in the metadata table at this point
        self.check_metadata_cursor([], self.with_ingest_uris)

        # Pick up the checkpoint
        self.conn.reconfigure(
            f'disaggregated=(checkpoint_meta="{checkpoint_meta}",checkpoint_lsn={checkpoint_lsn})')

        # Ensure that the shared metadata table has all the expected URIs
        self.check_shared_metadata(self.all_uris)

        # Ensure that the metadata cursor has all the expected URIs
        self.check_metadata_cursor(self.all_uris, self.ingest_uris)

        # Check tables after the restart, but before we step up as a leader
        for uri in self.all_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()

        self.check_metadata_cursor(self.with_ingest_uris)

        # Become the leader
        self.conn.reconfigure(f'disaggregated=(role="leader")')

        # Check tables again after stepping up
        for uri in self.all_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()

        # Do a few more updates to ensure that the tables continue to be writable
        value_prefix2 = 'bbb'
        self.session.begin_transaction()
        for uri in self.update_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                if i % 10 == 0:
                    cursor[str(i)] = value_prefix2 + str(i)
            cursor.close()
        self.session.commit_transaction("commit_timestamp=" + self.timestamp_str(2))

        # Ensure that the leader sees its own writes before a checkpoint
        for uri in self.update_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                if i % 10 == 0:
                    self.assertEqual(cursor[str(i)], value_prefix2 + str(i))
                else:
                    self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()
        for uri in self.same_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()

        # Ensure that the shared metadata table has all the expected URIs
        self.check_shared_metadata(self.all_uris)

        self.conn.set_timestamp("stable_timestamp=" + self.timestamp_str(2))
        self.session.checkpoint()
        (checkpoint_meta, checkpoint_lsn) = self.disagg_get_checkpoint_install()

        # Ensure that the shared metadata table has all the expected URIs after the checkpoint
        self.check_shared_metadata(self.all_uris)

        # Ensure that the leader sees its own writes after a checkpoint
        for uri in self.update_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                if i % 10 == 0:
                    self.assertEqual(cursor[str(i)], value_prefix2 + str(i))
                else:
                    self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()
        for uri in self.same_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()

        # Ensure that the shared metadata table has all the expected URIs
        self.check_shared_metadata(self.all_uris)

        # Ensure that the metadata cursor has all the expected URIs
        self.check_metadata_cursor(self.with_ingest_uris)

        #
        # ------------------------------ Restart 2 ------------------------------
        #

        # Step down to ensure that there are no more checkpoints
        self.conn.reconfigure(f'disaggregated=(role=follower)')

        # Reopen the connection
        self.restart_without_local_files(pickup_checkpoint=False)

        # Pick up the checkpoint
        self.conn.reconfigure(
            f'disaggregated=(checkpoint_meta="{checkpoint_meta}",checkpoint_lsn={checkpoint_lsn})')

        # Become the leader
        self.conn.reconfigure(f'disaggregated=(role="leader")')

        # Ensure that the shared metadata table has all the expected URIs
        self.check_shared_metadata(self.all_uris)

        self.check_metadata_cursor(self.all_uris, self.ingest_uris)

        # Check tables after the restart
        for uri in self.update_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                if i % 10 == 0:
                    self.assertEqual(cursor[str(i)], value_prefix2 + str(i))
                else:
                    self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()
        for uri in self.same_uris:
            cursor = self.session.open_cursor(uri, None, None)
            for i in range(self.nitems):
                self.assertEqual(cursor[str(i)], value_prefix + str(i))
            cursor.close()

        self.check_metadata_cursor(self.all_uris, self.ingest_uris)
