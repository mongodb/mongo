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

from contextlib import closing, contextmanager
import wiredtiger, wttest
from helper_disagg import disagg_test_class, gen_disagg_storages
from helper_layered_fast_truncate import LayeredFastTruncateConfigMixin
from wtscenario import make_scenarios

# A follower cursor stays correct when the read context changes under it: a newer checkpoint is
# adopted while a walk is stalled on a prepared update or positioned on a stable key, and an
# operation that finds nothing must not leave the session holding a stale snapshot.
@disagg_test_class
class test_layered_cursor38(LayeredFastTruncateConfigMixin, wttest.WiredTigerTestCase):
    test_name = __qualname__
    conn_config = 'disaggregated=(role="leader")'
    uri = f'layered:{test_name}'

    disagg_storages = gen_disagg_storages(disagg_only=True)
    directions = [
        ('forward', dict(forward=True)),
        ('backward', dict(forward=False)),
    ]
    scenarios = make_scenarios(disagg_storages, directions)

    # Keys are named by rank in walk order, so one layout serves both directions.
    def key(self, rank):
        return rank if self.forward else 100 - rank

    def rank(self, key):
        return key if self.forward else 100 - key

    def step(self, cursor):
        return cursor.next() if self.forward else cursor.prev()

    def step_back(self, cursor):
        return cursor.prev() if self.forward else cursor.next()

    def write(self, session, items, ts):
        with closing(session.open_cursor(self.uri)) as cursor:
            with self.transaction(session=session, commit_timestamp=ts):
                for rank, value in items:
                    cursor.set_key(self.key(rank))
                    if value is None:
                        self.assertEqual(cursor.remove(), 0)
                    else:
                        cursor.set_value(value)
                        self.assertEqual(cursor.insert(), 0)

    def write_both(self, items, ts):
        self.write(self.session, items, ts)
        self.write(self.session_follow, items, ts)

    # A removal of a key in the stable table. The follower replays it before adopting the
    # checkpoint that contains it.
    def remove_stable(self, items, ts):
        self.write_both(items, ts)

    def drain(self, step, cursor):
        ranks = []
        while True:
            ret = step()
            if ret != 0:
                break
            ranks.append(self.rank(cursor.get_key()))
        self.assertEqual(ret, wiredtiger.WT_NOTFOUND)
        return ranks

    def setup_follower(self, stable_ranks):
        self.session.create(self.uri, 'key_format=i,value_format=S')
        self.write(self.session, [(r, 'stable') for r in stable_ranks], 10)
        self.conn.set_timestamp('stable_timestamp=' + self.timestamp_str(10))
        self.session.checkpoint()
        self.conn_follow, self.session_follow = self.open_follower()
        self.disagg_wait_for_adoption(self.conn_follow)

    def adopt_leader_checkpoint(self, ts):
        self.conn.set_timestamp('stable_timestamp=' + self.timestamp_str(ts))
        self.session.checkpoint()
        self.disagg_advance_checkpoint_and_wait(self.conn_follow)

    # A follower transaction holding a prepared update on the key of rank 3. The yielded function
    # rolls it back and closes its session; the session is closed on exit if that was not called.
    @contextmanager
    def prepared_ingest_key(self):
        prep_session = self.conn_follow.open_session()
        released = False

        def release():
            nonlocal released
            prep_session.rollback_transaction()
            prep_session.close()
            released = True

        try:
            with closing(prep_session.open_cursor(self.uri)) as prep_cursor:
                prep_session.begin_transaction()
                prep_cursor[self.key(3)] = 'prepared'
            prep_session.prepare_transaction('prepare_timestamp=' + self.timestamp_str(25) +
                                             ',prepared_id=' + self.prepared_id_str(1))
            yield release
        finally:
            if not released:
                prep_session.close()

    # A walk stalls on a prepared ingest key (rank 3, prepared at 25), then a newer checkpoint that
    # deletes the key stable is parked on is adopted. The walk resumes under a new transaction at a
    # later read timestamp and neither skips nor repeats a key.
    #
    # The stable table holds the stable ranks at 10 and the ingest table the ingest ranks at 20. The
    # first walk reads at 30 and returns the visited ranks before it stalls. The leader removes
    # delete_rank at delete_ts and the follower adopts that checkpoint. The resumed walk reads at
    # read_ts and must return expect_forward, or expect_reverse when walking against its direction.
    def check_stall_then_adopt(self, *, stable, ingest, visited, delete_rank, delete_ts,
                               read_ts, expect_forward, expect_reverse, reverse, retry_first):
        self.setup_follower(stable)
        self.write_both([(r, 'ingest') for r in ingest], 20)

        session = self.session_follow
        with self.prepared_ingest_key() as release_prepared:
            with closing(session.open_cursor(self.uri)) as cursor:
                session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
                for rank in visited:
                    self.assertEqual(self.step(cursor), 0)
                    self.assertEqual(self.rank(cursor.get_key()), rank)
                self.assertRaisesException(wiredtiger.WiredTigerError, lambda: self.step(cursor),
                                           '/conflict with a prepared update/')
                session.commit_transaction()

                self.remove_stable([(delete_rank, None)], delete_ts)
                self.adopt_leader_checkpoint(delete_ts)

                session.begin_transaction('read_timestamp=' + self.timestamp_str(read_ts))
                if retry_first:
                    self.assertRaisesException(wiredtiger.WiredTigerError,
                                               lambda: self.step(cursor),
                                               '/conflict with a prepared update/')
                release_prepared()
                if reverse:
                    actual = self.drain(lambda: self.step_back(cursor), cursor)
                    expected = expect_reverse
                else:
                    actual = self.drain(lambda: self.step(cursor), cursor)
                    expected = expect_forward
                session.rollback_transaction()
        self.assertEqual(actual, expected)

    parked_deleted = dict(stable=[4, 6], ingest=[1, 5], visited=[1], delete_rank=4, delete_ts=20,
                          read_ts=30, expect_forward=[5, 6], expect_reverse=[1])
    later_read_delete = dict(stable=[2, 6], ingest=[1, 5], visited=[1, 2], delete_rank=6,
                             delete_ts=35, read_ts=40, expect_forward=[5], expect_reverse=[2, 1])
    returned_deleted = dict(stable=[2, 6], ingest=[1, 5], visited=[1, 2], delete_rank=2,
                            delete_ts=35, read_ts=40, expect_forward=[5, 6], expect_reverse=[1])

    # The stable key parked on is deleted by the adopted checkpoint.
    def test_stall_parked_stable_key_deleted(self):
        self.check_stall_then_adopt(**self.parked_deleted, reverse=False, retry_first=False)

    def test_stall_parked_stable_key_deleted_retry_first(self):
        self.check_stall_then_adopt(**self.parked_deleted, reverse=False, retry_first=True)

    def test_stall_parked_stable_key_deleted_reverse(self):
        self.check_stall_then_adopt(**self.parked_deleted, reverse=True, retry_first=False)

    def test_stall_parked_stable_key_deleted_reverse_retry_first(self):
        self.check_stall_then_adopt(**self.parked_deleted, reverse=True, retry_first=True)

    # The stable key behind the stall is deleted at a timestamp the later read timestamp sees.
    def test_stall_delete_visible_at_later_read(self):
        self.check_stall_then_adopt(**self.later_read_delete, reverse=False, retry_first=False)

    def test_stall_delete_visible_at_later_read_reverse(self):
        self.check_stall_then_adopt(**self.later_read_delete, reverse=True, retry_first=False)

    # The last stable key returned before the stall is the one deleted.
    def test_stall_returned_stable_key_deleted(self):
        self.check_stall_then_adopt(**self.returned_deleted, reverse=False, retry_first=False)

    def test_stall_returned_stable_key_deleted_reverse(self):
        self.check_stall_then_adopt(**self.returned_deleted, reverse=True, retry_first=False)

    # A walk against its natural direction stalls on a prepared ingest key while parked on a stable
    # key, that key is removed by an adopted checkpoint, and the walk resumes under a later read
    # timestamp, optionally stalling again first.
    def check_stall_walking_back(self, retry_first):
        self.setup_follower([4, 6])
        self.write_both([(1, 'ingest'), (5, 'ingest')], 20)

        session = self.session_follow
        with self.prepared_ingest_key() as release_prepared:
            with closing(session.open_cursor(self.uri)) as cursor:
                session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
                for rank in (6, 5, 4):
                    self.assertEqual(self.step_back(cursor), 0)
                    self.assertEqual(self.rank(cursor.get_key()), rank)
                self.assertRaisesException(wiredtiger.WiredTigerError,
                                           lambda: self.step_back(cursor),
                                           '/conflict with a prepared update/')
                session.commit_transaction()

                self.remove_stable([(4, None)], 35)
                self.adopt_leader_checkpoint(35)

                session.begin_transaction('read_timestamp=' + self.timestamp_str(40))
                if retry_first:
                    self.assertRaisesException(wiredtiger.WiredTigerError,
                                               lambda: self.step_back(cursor),
                                               '/conflict with a prepared update/')
                release_prepared()
                actual = self.drain(lambda: self.step_back(cursor), cursor)
                session.rollback_transaction()
        self.assertEqual(actual, [1])

    def test_stall_walking_back(self):
        self.check_stall_walking_back(retry_first=False)

    def test_stall_walking_back_retry_first(self):
        self.check_stall_walking_back(retry_first=True)

    # A cursor left positioned on a stable key survives the transaction ending, the leader removing
    # that key and the follower adopting the resulting checkpoint, then stepping under a later read
    # timestamp that sees the removal.
    def test_positioned_stable_key_removed_across_transactions(self):
        self.setup_follower([2, 6])
        self.write_both([(1, 'ingest')], 20)
        session = self.session_follow
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
            for rank in (1, 2):
                self.assertEqual(self.step(cursor), 0)
                self.assertEqual(self.rank(cursor.get_key()), rank)
            session.commit_transaction()

            self.remove_stable([(2, None)], 35)
            self.adopt_leader_checkpoint(35)

            session.begin_transaction('read_timestamp=' + self.timestamp_str(40))
            actual = self.drain(lambda: self.step(cursor), cursor)
            session.rollback_transaction()
        self.assertEqual(actual, [6])

    # Every stable key at or after the one the cursor is parked on is removed by the adopted
    # checkpoint, so the walk under the later read timestamp ends.
    def test_positioned_stable_key_and_rest_removed_across_transactions(self):
        self.setup_follower([2, 6])
        self.write_both([(1, 'ingest')], 20)
        session = self.session_follow
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
            for rank in (1, 2):
                self.assertEqual(self.step(cursor), 0)
                self.assertEqual(self.rank(cursor.get_key()), rank)
            session.commit_transaction()

            self.remove_stable([(2, None), (6, None)], 35)
            self.adopt_leader_checkpoint(35)

            session.begin_transaction('read_timestamp=' + self.timestamp_str(40))
            actual = self.drain(lambda: self.step(cursor), cursor)
            session.rollback_transaction()
        self.assertEqual(actual, [])

    # The first operation under the later read timestamp is a positioned update on the key the
    # cursor is parked on, which does not step. The walk then continues from it.
    def test_positioned_update_before_step(self):
        self.setup_follower([2, 6])
        self.write_both([(1, 'ingest')], 20)
        session = self.session_follow
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
            for rank in (1, 2):
                self.assertEqual(self.step(cursor), 0)
                self.assertEqual(self.rank(cursor.get_key()), rank)
            session.commit_transaction()

            self.remove_stable([(2, None)], 35)
            self.adopt_leader_checkpoint(35)

            session.begin_transaction('read_timestamp=' + self.timestamp_str(40))
            cursor.set_value('updated')
            self.assertEqual(cursor.update(), 0)
            self.assertEqual(self.rank(cursor.get_key()), 2)
            actual = self.drain(lambda: self.step(cursor), cursor)
            session.rollback_transaction()
        self.assertEqual(actual, [6])

    # The cursor is positioned on an ingest key while stable is only the alternate, parked on a key
    # the adopted checkpoint removes.
    def test_stable_alternate_parked_key_removed(self):
        self.setup_follower([2, 6])
        self.write_both([(1, 'ingest')], 20)
        session = self.session_follow
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
            self.assertEqual(self.step(cursor), 0)
            self.assertEqual(self.rank(cursor.get_key()), 1)
            session.commit_transaction()

            self.remove_stable([(2, None)], 35)
            self.adopt_leader_checkpoint(35)

            session.begin_transaction('read_timestamp=' + self.timestamp_str(40))
            actual = self.drain(lambda: self.step(cursor), cursor)
            session.rollback_transaction()
        self.assertEqual(actual, [6])

    # The later transaction reads at an earlier timestamp, at which the key the cursor is parked on
    # is not yet visible in the adopted checkpoint.
    def test_positioned_stable_key_invisible_at_earlier_read(self):
        self.setup_follower([2])
        self.write(self.session, [(6, 'late')], 30)
        self.adopt_leader_checkpoint(30)
        session = self.session_follow
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction('read_timestamp=' + self.timestamp_str(40))
            for rank in (2, 6):
                self.assertEqual(self.step(cursor), 0)
                self.assertEqual(self.rank(cursor.get_key()), rank)
            session.commit_transaction()

            self.write(self.session, [(9, 'newer')], 45)
            self.adopt_leader_checkpoint(45)

            session.begin_transaction('read_timestamp=' + self.timestamp_str(20))
            actual = self.drain(lambda: self.step(cursor), cursor)
            session.rollback_transaction()
        self.assertEqual(actual, [])

    # The same, but the removal is not visible to the later read timestamp: the walk continues from
    # the key it was parked on.
    def test_positioned_stable_key_kept_across_transactions(self):
        self.setup_follower([2, 6])
        self.write_both([(1, 'ingest')], 20)
        session = self.session_follow
        with closing(session.open_cursor(self.uri)) as cursor:
            session.begin_transaction('read_timestamp=' + self.timestamp_str(30))
            for rank in (1, 2):
                self.assertEqual(self.step(cursor), 0)
                self.assertEqual(self.rank(cursor.get_key()), rank)
            session.commit_transaction()

            self.remove_stable([(2, None)], 35)
            self.adopt_leader_checkpoint(35)

            session.begin_transaction('read_timestamp=' + self.timestamp_str(32))
            actual = self.drain(lambda: self.step(cursor), cursor)
            session.rollback_transaction()
        self.assertEqual(actual, [6])


# An operation that finds nothing leaves no constituent positioned. The session must then drop the
# snapshot it took, as a table cursor does, so later reads see newer commits and the follower can
# adopt newer checkpoints.
@disagg_test_class
class test_layered_cursor38_snapshot(LayeredFastTruncateConfigMixin, wttest.WiredTigerTestCase):
    test_name = __qualname__
    conn_config = 'disaggregated=(role="leader")'
    uri = f'layered:{test_name}'

    snapshot_ops = [
        ('search_not_found', dict(snapshot_op='search')),
        ('walk_to_end', dict(snapshot_op='walk')),
        ('search_found_not_found', dict(snapshot_op='search_found')),
    ]
    isolations = [
        ('autocommit', dict(isolation=None)),
        ('read_committed', dict(isolation='read-committed')),
    ]
    scenarios = make_scenarios(gen_disagg_storages(disagg_only=True),
                               test_layered_cursor38.directions, snapshot_ops, isolations)

    key = test_layered_cursor38.key
    step = test_layered_cursor38.step
    write = test_layered_cursor38.write
    setup_follower = test_layered_cursor38.setup_follower

    def find_nothing(self, cursor):
        if self.snapshot_op == 'walk':
            ret = self.step(cursor)
            while ret == 0:
                ret = self.step(cursor)
            self.assertEqual(ret, wiredtiger.WT_NOTFOUND)
            return
        if self.snapshot_op == 'search_found':
            cursor.set_key(self.key(7))
            self.assertEqual(cursor.search(), 0)
        cursor.set_key(self.key(2))
        self.assertEqual(cursor.search(), wiredtiger.WT_NOTFOUND)

    def test_not_found_releases_snapshot(self):
        self.setup_follower([5, 7])
        session = self.session_follow
        cursor = session.open_cursor(self.uri)
        if self.isolation is not None:
            session.begin_transaction('isolation=' + self.isolation)
        self.find_nothing(cursor)

        # Another session commits a key, which the same cursor must now see.
        self.write(self.session, [(9, 'new')], 20)
        writer = self.conn_follow.open_session()
        self.write(writer, [(9, 'new')], 20)
        writer.close()
        cursor.set_key(self.key(9))
        self.assertEqual(cursor.search(), 0)
        self.assertEqual(cursor.get_value(), 'new')
        cursor.close()
        if self.isolation is not None:
            session.rollback_transaction()

    def test_not_found_does_not_block_adoption(self):
        self.setup_follower([5, 7])
        session = self.session_follow
        cursor = session.open_cursor(self.uri)
        if self.isolation is not None:
            session.begin_transaction('isolation=' + self.isolation)
        self.find_nothing(cursor)

        self.write(self.session, [(9, 'new')], 20)
        self.conn.set_timestamp('stable_timestamp=' + self.timestamp_str(20))
        self.session.checkpoint()
        self.disagg_advance_checkpoint_and_wait(self.conn_follow, timeout=20)
        cursor.close()
        if self.isolation is not None:
            session.rollback_transaction()
