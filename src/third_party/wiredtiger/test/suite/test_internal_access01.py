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
#
# test_internal_access01.py
#   Check which session APIs and tools may access internal objects directly, following the access
#   matrix in the internal table access documentation.

from contextlib import closing
import errno, importlib.util, sys
from pathlib import Path
from unittest import mock
import wiredtiger, wttest
from helper_disagg import disagg_test_class
from suite_subprocess import suite_subprocess
from wtscenario import make_scenarios

DEBUG_CONFIG = 'debug=(allow_internal_access=true)'

def load_wt_cmp_uri():
    path = Path(__file__).resolve().parents[2] / 'tools' / 'wt_cmp_uri.py'
    with mock.patch.object(sys, 'path', [str(path.parent)] + sys.path):
        spec = importlib.util.spec_from_file_location('wt_cmp_uri', path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    return module

# The operations, the rows of the access matrix. Each runs on the test's operation session.
def op_open_cursor(t, uri):
    t.op_session.open_cursor(uri).close()

def op_statistics(t, uri):
    t.op_session.open_cursor('statistics:' + uri).close()

def op_release_evict(t, uri):
    t.op_session.open_cursor(uri, None, 'debug=(release_evict)').close()

def op_create(t, uri):
    t.op_session.create(uri, t.config)

def op_create_source(t, uri):
    # Use the object as the source if it is a file, otherwise the file of the same name.
    source = uri if uri.startswith('file:') else 'file:' + uri.split(':', 1)[1] + '.wt'
    t.op_session.create('table:alias', f'{t.config},source="{source}"')

def op_alter(t, uri):
    t.op_session.alter(uri, 'access_pattern_hint=none')

def op_compact(t, uri):
    t.op_session.compact(uri)

def op_truncate(t, uri):
    t.op_session.truncate(uri, None, None, None)

def op_publish(t, uri):
    t.op_session.publish(uri)

def op_drop(t, uri):
    t.op_session.drop(uri)

def op_verify(t, uri):
    t.op_session.verify(uri)

def op_salvage(t, uri):
    t.op_session.salvage(uri)

def op_wt_utility(t, uri):
    t.runWt(['dump', uri], outfilename='dump.out')

def op_wt_cmp_uri(t, uri):
    cursor = load_wt_cmp_uri().wt_open(t.conn, None, uri)
    cursor.session.close()

# Expected outcomes: success, or the error of the rule rejecting the object.
OK = 'ok'
NAME_SPACE = '/"WiredTiger" name space may not be used/'
INTERNAL = '/direct access to an internal table is not allowed/'
GROUPING = '/grouping characters/'
NO_PREFIX = '/no colon separator/'
BUSY = 'busy'  # Allowed, but the connection always has the object open.
NA = None

# Object kinds, the columns of the access matrix.
ORDINARY, WIREDTIGER, METADATA, CONSTITUENT, BAD_GROUPING, BAD_PREFIX = range(6)

# The access matrix: the expected outcome of each operation for each object kind, for application
# sessions in diagnostic builds.
#                     ordinary  WiredTiger  metadata    constituent grouping  no prefix
access_matrix = {
    # Cursors.
    op_open_cursor:    (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    # Schema and mutation APIs, including create with an explicit source.
    op_create:         (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    op_create_source:  (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NA),
    op_alter:          (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    op_compact:        (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    op_truncate:       (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    op_publish:        (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    op_drop:           (OK,     NAME_SPACE, NAME_SPACE, INTERNAL,   GROUPING, NO_PREFIX),
    # Verification and salvage may use the WiredTiger name space.
    op_verify:         (OK,     OK,         BUSY,       INTERNAL,   GROUPING, NO_PREFIX),
    op_salvage:        (OK,     OK,         BUSY,       INTERNAL,   GROUPING, NO_PREFIX),
    # Debugging tools, statistics and evict-on-release cursors are not restricted.
    op_statistics:     (OK,     OK,         OK,         OK,         NA,       NA),
    op_release_evict:  (OK,     OK,         OK,         OK,         NA,       NA),
    op_wt_utility:     (OK,     OK,         OK,         OK,         NA,       NA),
    op_wt_cmp_uri:     (OK,     OK,         OK,         OK,         NA,       NA),
}

# Checks that are not enforced or available in release builds.
diagnostic_only = (op_open_cursor,)

# Debug sessions may open any cursor on any well-formed object.
debug_operations = (op_open_cursor, op_statistics, op_release_evict)
sessions = [
    ('application', dict(debug=False)),
    ('debug', dict(debug=True)),
]

# Combine sessions, objects and operations, leaving out cases the matrix, the session or the object
# does not support.
def access_scenarios(objects, unsupported=()):
    def include(name, d):
        op, kind = d['op'], d['kind']
        if access_matrix[op][kind] is NA or op in unsupported:
            return False
        if op not in d.get('operations', access_matrix) or op in d.get('unsupported', ()):
            return False
        return not d['debug'] or (op in debug_operations and kind not in (BAD_GROUPING, BAD_PREFIX))
    operations = [(op.__name__[3:], dict(op=op)) for op in access_matrix]
    return make_scenarios(sessions, objects, operations, include=include)

# Run each operation of the access matrix on each object and check the expected outcome.
class internal_access_matrix(suite_subprocess):
    config = 'key_format=S,value_format=S'

    def test_access(self):
        if self.debug:
            self.op_session = self.conn.open_session(DEBUG_CONFIG)
            expected = OK
        else:
            self.op_session = self.session
            expected = access_matrix[self.op][self.kind]

        # Release builds do not enforce name-space or internal-table restrictions.
        # Open cursors are allowed to continue, while other restricted operations are skipped.
        if not wiredtiger.diagnostic_build():
            if expected in (NAME_SPACE, INTERNAL):
                if self.op == op_open_cursor:
                    expected = OK
                else:
                    self.skipTest('the check only runs in diagnostic builds')
            elif expected != OK and self.op in diagnostic_only:
                self.skipTest('the check only runs in diagnostic builds')

        operation = lambda: self.op(self, self.uri)
        if expected == OK:
            operation()
        elif expected == BUSY:
            with self.assertRaises(wiredtiger.WiredTigerError) as error:
                operation()
            self.assertIn(wiredtiger.wiredtiger_strerror(errno.EBUSY), str(error.exception))
        else:
            self.assertRaisesWithMessage(wiredtiger.WiredTigerError, operation, expected)

# Global objects: application tables, the WiredTiger name space and malformed URIs.
@wttest.skip_for_hook('disagg', 'layered objects are checked by test_internal_access01_layered')
class test_internal_access01(internal_access_matrix, wttest.WiredTigerTestCase):
    config = 'key_format=S,value_format=S,columns=(k,v)'
    objects = [
        ('ordinary_table', dict(uri='table:ordinary', kind=ORDINARY)),
        # A projection is not part of the object name.
        ('projection', dict(uri='table:ordinary(k,v)', kind=ORDINARY,
            operations=(op_open_cursor, op_release_evict))),
        ('wiredtiger_table', dict(uri='table:WiredTigerApp', kind=WIREDTIGER)),
        ('metadata', dict(uri='file:WiredTiger.wt', kind=METADATA)),
        # FIXME-WT-19341: verify and salvage need the history store exclusively, which a running
        # eviction thread cannot tolerate.
        ('history_store', dict(uri='file:WiredTigerHS.wt', kind=WIREDTIGER,
            unsupported=(op_verify, op_salvage))),
        ('too_many_colons', dict(uri='table:a:b:c', kind=BAD_GROUPING)),
        ('no_prefix', dict(uri='ordinary', kind=BAD_PREFIX)),
    ]
    scenarios = access_scenarios(objects)

    def setUp(self):
        super().setUp()
        self.session.create('table:ordinary', self.config)
        with closing(self.conn.open_session(DEBUG_CONFIG)) as debug:
            debug.create('table:WiredTigerApp', self.config)

# Layered objects: the layered table, its ingest and stable constituents and shared metadata.
@disagg_test_class
class test_internal_access01_layered(internal_access_matrix, wttest.WiredTigerTestCase):
    conn_config = 'disaggregated=(role=leader,lose_all_my_data=true)'
    objects = [
        # Layered tables do not support alter, salvage or truncate by URI.
        ('layered_table', dict(uri='layered:ordinary', kind=ORDINARY,
            unsupported=(op_alter, op_salvage, op_truncate))),
        ('ingest', dict(uri='file:ordinary.wt_ingest', kind=CONSTITUENT)),
        ('stable', dict(uri='file:ordinary.wt_stable', kind=CONSTITUENT)),
        ('shared_metadata', dict(uri='file:WiredTigerShared.wt_stable', kind=METADATA)),
    ]
    # Disaggregated storage does not support compaction or the wt utility.
    scenarios = access_scenarios(objects, unsupported=(op_compact, op_wt_utility))

    def setUp(self):
        super().setUp()
        self.session.create('layered:ordinary', self.config)
        with closing(self.session.open_cursor('layered:ordinary')) as cursor:
            with self.transaction(commit_timestamp=1):
                cursor['key'] = 'value'
        self.conn.set_timestamp('stable_timestamp=1')
        self.session.checkpoint()
