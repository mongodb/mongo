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
from helper_layered_stepdown import LayeredStepdownMixin
from wtscenario import make_scenarios

# A prepared transaction is still open when the node steps down. Its owner resolves it after the
# step-down, or inside the asynchronous step-down window. The resolution must be visible to the
# follower's readers and must survive a later step-up.
@disagg_test_class
class test_layered_prepare15(LayeredStepdownMixin, wttest.WiredTigerTestCase):
    uri = 'layered:test_layered_prepare15'
    key = 'key'
    old_value = 'old'
    new_value = 'new'
    prepare_ts = 20
    step_down_ts = 25
    resolve_ts = 30

    disagg_storages = gen_disagg_storages(disagg_only=True)
    step_downs = [
        ('blocking', dict(async_step_down=False, resolve_in_window=False)),
        ('async', dict(async_step_down=True, resolve_in_window=False)),
        ('async_window', dict(async_step_down=True, resolve_in_window=True)),
    ]
    resolutions = [
        ('commit', dict(commit=True)),
        ('rollback', dict(commit=False)),
    ]
    preserve = [
        ('preserve_prepared', dict(preserve_prepared=True)),
        ('no_preserve_prepared', dict(preserve_prepared=False)),
    ]
    scenarios = make_scenarios(disagg_storages, step_downs, resolutions, preserve)

    def conn_config(self):
        return 'statistics=(all),precise_checkpoint=true,' + \
            f'preserve_prepared={str(self.preserve_prepared).lower()},' + \
            'disaggregated=(role="leader")'

    # Leave a prepared update to the key open in the returned session.
    def prepare(self):
        self.set_global_ts(1, 1)
        self.session.create(self.uri, 'key_format=S,value_format=S')
        self.write_at(self.uri, {self.key: self.old_value}, 10)
        self.set_global_ts(10, 10)
        self.session.checkpoint()

        prepare_session = self.conn.open_session()
        cursor = prepare_session.open_cursor(self.uri)
        prepare_session.begin_transaction()
        cursor[self.key] = self.new_value
        cursor.close()
        prepare_session.prepare_transaction('prepare_timestamp=' + self.timestamp_str(self.prepare_ts) +
            ',prepared_id=' + self.prepared_id_str(1))
        return prepare_session

    def step_down(self):
        if self.async_step_down:
            self.set_step_down_ts(self.step_down_ts)
            self.complete_step_down(self.step_down_ts)
        else:
            self.set_global_ts(10, self.step_down_ts)
            self.session.checkpoint()
            self.conn.reconfigure('disaggregated=(role="follower")')

    def resolve(self, session):
        if self.commit:
            session.commit_transaction(
                'commit_timestamp=' + self.timestamp_str(self.resolve_ts) +
                ',durable_timestamp=' + self.timestamp_str(self.resolve_ts))
        else:
            session.rollback_transaction(
                'rollback_timestamp=' + self.timestamp_str(self.resolve_ts))
        session.close()

    # Step the node down, resolving the prepared transaction where the scenario places it.
    def step_down_and_resolve(self, prepare_session):
        if self.resolve_in_window:
            self.set_step_down_ts(self.step_down_ts)
            self.resolve(prepare_session)
            self.complete_step_down(self.step_down_ts)
        else:
            self.step_down()
            self.resolve(prepare_session)

    def expected_after_resolve(self):
        return self.new_value if self.commit else self.old_value

    def check_value(self, expected):
        self.assertEqual(self.read_kvs_at(self.uri, self.resolve_ts + 10), {self.key: expected})

    # Checkpoint the resolution so the table can be verified at teardown.
    def checkpoint_resolution(self):
        self.set_global_ts(10, self.resolve_ts)
        self.session.checkpoint()

    def test_resolution_visible_to_follower_readers(self):
        self.step_down_and_resolve(self.prepare())
        self.check_value(self.expected_after_resolve())

    def test_resolution_survives_step_up(self):
        self.step_down_and_resolve(self.prepare())

        self.conn.reconfigure('disaggregated=(role="leader")')
        self.check_value(self.expected_after_resolve())
        self.checkpoint_resolution()

if __name__ == '__main__':
    wttest.run()
