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
# [TEST_TAGS]
# ignored_file
# [END_TAGS]

# hook_disagg.py
#
# Substitute layered tables for regular (row-store) tables in Python tests.
#
# These hooks are intended for basic testing.  There are several
# pieces of functionality here.
#
# 1. We add disaggregated storage parameters to the config when calling wiredtiger_open()
#
# 2. When creating a table, we add options to use the page_log service.
#
# 3. We stub out some functions that aren't supported by disaggregated storage.
#
# To run, for example, the cursor tests with these hooks enabled:
#     ../test/suite/run.py --hook disagg cursor
#
from __future__ import print_function

from contextlib import closing
import os, re, unittest, wthooks, wttest
from wttest import WiredTigerTestCase
from helper_disagg import DisaggConfigMixin, gen_disagg_storages, disagg_ignore_expected_output

def _query_schema_epoch(connection, name):
    """Return the named schema epoch as an integer."""
    return int(connection.query_timestamp(f"get={name}"), 16)

def seed_stable_schema_epoch(connection):
    """Initialize the stable schema epoch on a newly opened connection."""
    # Stable is unset after open but the last checkpoint tells us where to resume.
    last_checkpoint_epoch = _query_schema_epoch(
        connection, "last_disaggregated_schema_epoch"
    )

    # Zero disables schema epochs, therefore we should start new databases at 1.
    epoch = max(last_checkpoint_epoch, 1)
    connection.set_timestamp(f"stable_disaggregated_schema_epoch={epoch:x}")

def publish_then_advance_stable_epoch(session, uri):
    """Publish a schema change and advance stable. Callers must exclude no-ops."""
    connection = session.connection

    # Advancing stable after each publish lets us use it as the epoch counter.
    epoch = _query_schema_epoch(connection, "stable_disaggregated_schema_epoch") + 1
    session.publish(uri, f"disaggregated=(schema_epoch={epoch:x})")

    # Advance now so writes can evict pages before the next checkpoint.
    connection.set_timestamp(f"stable_disaggregated_schema_epoch={epoch:x}")

# These are the hook functions that are run when particular APIs are called.

def page_log_extension_entry(path, config):
    if config is None:
        return f'"{path}"'
    return f'"{path}"=(config="{config}")'

def key_provider_extension_entry(path):
    return f'"{path}"=(early_load=true,config="verbose=-1,key_expires=0")'

# Add the local storage extension whenever we call wiredtiger_open
def wiredtiger_open_replace(orig_wiredtiger_open, homedir, conn_config):

    disagg_storages = gen_disagg_storages()
    testcase = WiredTigerTestCase.getCurrentTestCase()
    platform_api = testcase.platform_api
    disagg_parameters = platform_api.getDisaggParameters()
    page_log_name = disagg_parameters.page_log
    page_log_config = disagg_parameters.config
    key_provider = disagg_parameters.key_provider

    valid_page_log = False
    # Construct the configuration string based on the storage source.
    for disagg_details in disagg_storages:
        if (testcase.getDisaggParameters().page_log == disagg_details[0]):
            valid_page_log = True

    if valid_page_log == False:
        raise AssertionError('Invalid page_log passed in the argument.')

    # If there is already disagg storage enabled, we shouldn't enable it here.
    # We might attempt to let the wiredtiger_open complete without alteration,
    # however, we alter several other API methods that would do weird things with
    # a different disagg_storage configuration. So better to skip the test entirely.
    if 'disaggregated=' in conn_config:
        skip_test("cannot run disagg hook on a test that already uses disagg storage")

    # Similarly if this test is already set up to run disagg vs non-disagg scenario, let's
    # not get in the way.
    if hasattr(testcase, 'disagg_conn_config'):
        skip_test("cannot run disagg hook on a test that already includes DisaggConfigMixin")

    if 'in_memory=true' in conn_config:
        skip_test("cannot run disagg hook on a test that is in-memory")

    # FIXME-WT-17177: Read-only connections are currently not supported for disagg.
    if re.search(r'(^|,)\s*readonly(?:\s*=\s*(?:true|1))?\s*(,|$)', conn_config):
        skip_test("cannot run disagg hook on a test that uses read-only connections")

    if 'compatibility=' in conn_config:
        skip_test("cannot run disagg hook on a test that requires compatibility in the config string")

    page_log_extension = WiredTigerTestCase.findExtension('page_log', page_log_name)
    if len(page_log_extension) == 0:
        raise RuntimeError(page_log_name + ' storage source extension not found')

    key_provider_extension = None
    if (key_provider is not None):
        key_provider_extension = WiredTigerTestCase.findExtension('test', "key_provider")
        if len(key_provider_extension) == 0:
            raise RuntimeError(key_provider_extension[0] + ' key provider extension not found')

    WiredTigerTestCase.verbose(None, 3, f'role={disagg_parameters.role}')

    # Merge verbose=[layered] with any existing verbose settings in conn_config.
    # WiredTiger's config parser takes the last occurrence of a duplicate key in a single
    # config string, so naively appending ',verbose=[layered]' would override any verbose
    # categories the test already set.
    # Instead, inject 'layered' into the existing list, or add a fresh verbose=[layered].
    verbose_re = re.compile(r'verbose=\[([^\]]*)\]')
    verbose_match = verbose_re.search(conn_config)
    if verbose_match:
        existing_verbose = verbose_match.group(1)
        conn_config = verbose_re.sub(f'verbose=[{existing_verbose},layered]', conn_config, count=1)
        disagg_verbose_config = ''
    else:
        disagg_verbose_config = ',verbose=[layered]'

    # Tests running under the hook predate the commit-timestamp requirement for disaggregated
    # tables; dedicated disagg tests set their own connection config and keep the check.
    # Merge into an existing debug_mode category: a duplicate key would override, and a regex
    # stops at the first ')' so nested subcategories need a scan for the matching close.
    debug_key = 'debug_mode=('
    start = conn_config.find(debug_key)
    if start >= 0:
        open_paren = start + len(debug_key) - 1
        depth = 0
        close_paren = -1
        for i in range(open_paren, len(conn_config)):
            if conn_config[i] == '(':
                depth += 1
            elif conn_config[i] == ')':
                depth -= 1
                if depth == 0:
                    close_paren = i
                    break
        if close_paren < 0:
            raise Exception('hook_disagg: bad debug_mode in config "%s"' % conn_config)
        conn_config = conn_config[:close_paren] + ',disagg_commit_ts_optional=true' + \
            conn_config[close_paren:]
        disagg_debug_config = ''
    else:
        disagg_debug_config = ',debug_mode=(disagg_commit_ts_optional=true)'

    disagg_config = disagg_verbose_config + disagg_debug_config \
        + f',disaggregated=(role="{disagg_parameters.role}"' \
        + f',page_log={page_log_name})'

    # Mark the test case whether the connection is a disagg leader or follower.
    # This is used for the initial state.
    #
    # We'd really like to mark this on the connection object itself, since there may well be
    # multiple connections in a test (and we might want them to have different roles in the future).
    # But marking the connection object with a regular attribute does not work with SWIG.
    #
    # To elaborate, if we set conn.foo = 1, and later open a session and cursors, then from a cursor
    # intercept function, we can get the connection via:
    #   myconn = cursor.session.connection
    # Then myconn will be an entirely new Python object from the original conn, but both are
    # backed by the same connection. In other words, myconn is created on the fly by SWIG, and
    # it won't have the foo attribute we originally set.
    #
    # This doesn't matter too much in this case, because we're usually hooking into tests with
    # a single connection.
    testcase.disagg_leader = (disagg_parameters.role == "leader")

    # Build the extension strings, we'll need to merge it with any extensions
    # already in the configuration.
    ext_string = 'extensions=['
    start = conn_config.find(ext_string)
    if start >= 0:
        end = conn_config.find(']', start)
        if end < 0:
            raise Exception('hook_disagg: bad extensions in config \"%s\"' % conn_config)
        ext_string = conn_config[start: end]

    def should_bump_cache(test) -> (bool):
        test_class = str(test).strip().split('.', 1)[0]
        bump_tests = {
            'test_cache_evict_config02', # Inserts large values
            'test_error_info02',         # Inserts large values
        }
        return str(test_class) in bump_tests

    if should_bump_cache(testcase): # bump for specific tests
        if not page_log_config:
            page_log_config = "cache_size_mb=2048"
        elif "cache_size_mb=" not in page_log_config: # don't override user-specified size
            page_log_config = f"cache_size_mb=2048,{page_log_config}"

    ext_lib = page_log_extension_entry(page_log_extension[0], page_log_config)

    extensions = f'{ext_string},{ext_lib}'
    if key_provider:
        extensions += f',{key_provider_extension_entry(key_provider_extension[0])}'
    extensions += ']'

    # Save the hook-injected extensions so runWt can pass them to the external wt utility.
    testcase.hook_extensions = extensions

    disagg_config += f',{extensions}'

    config = conn_config + disagg_config

    WiredTigerTestCase.verbose(None, 3, f'    Calling wiredtiger_open({homedir}, {config})')

    result = orig_wiredtiger_open(homedir, config)
    # Disaggregated storage generates some extra verbose output which must be ignored.
    disagg_ignore_expected_output(testcase)

    if disagg_parameters.schema_epochs:
        seed_stable_schema_epoch(result)

    return result

def testcase_has_failed():
    testcase = WiredTigerTestCase.getCurrentTestCase()
    return testcase.failed()

def testcase_has_skipped():
    testcase = WiredTigerTestCase.getCurrentTestCase()
    return testcase.skipped

def skip_test(comment):
    testcase = WiredTigerTestCase.getCurrentTestCase()
    testcase.skipTest(comment)

def mark_as_layered(uri):
    testcase = WiredTigerTestCase.getCurrentTestCase()
    testcase.layered_uris.add(uri)

def marked_as_non_layered(uri):
    testcase = WiredTigerTestCase.getCurrentTestCase()
    return uri in testcase.non_layered_uris

def is_layered(uri):
    testcase = WiredTigerTestCase.getCurrentTestCase()
    return uri in testcase.layered_uris

# If the uri has been marked as layered, then transform to a layered uri
def replace_uri(uri):
    if uri == None:
        return None
    testcase = WiredTigerTestCase.getCurrentTestCase()
    disagg_parameters = testcase.platform_api.getDisaggParameters()
    # Handle statistics: or statistics:<uri>
    stat_prefix = 'statistics:'
    if uri.startswith(stat_prefix):
        return 'statistics:' + replace_uri(uri[len(stat_prefix):])
    if is_layered(uri) and disagg_parameters.table_prefix == "layered":
        return uri.replace("table:", "layered:")
    else:
        return uri

def layered_table_exists(session, uri):
    with closing(session.open_cursor('metadata:')) as cursor:
        cursor.set_key('layered:' + uri.split(':', 1)[1])
        return cursor.search() == 0

# Called to replace Session.alter.
def session_alter_replace(orig_session_alter, session_self, uri, config):
    uri = replace_uri(uri)
    return orig_session_alter(session_self, uri, config)

# Called to replace Session.checkpoint.
def session_checkpoint_replace(orig_session_checkpoint, session_self, config):
    # We cannot do named checkpoints with disagg storage objects.
    # We can't really continue the test without the name, as the name will certainly be used.
    if config == None:
        config = ''
    if 'name=' in config:
        skip_test('named checkpoints do not work in disagg storage')
    return orig_session_checkpoint(session_self, config)

# Called to replace Session.compact
def session_compact_replace(orig_session_compact, session_self, uri, config):
    # Compaction is not supported on disaggregated tables.
    skip_test('Compaction is not supported in disagg storage')

# Called to replace Session.create
# Disaggregated tables don't support page sizes above this limit.
DISAGG_MAX_PAGE_SIZE = 32 * 1024 * 1024 + 64 * 1024

# Return whether a table config has an internal_page_max or leaf_page_max above the disagg limit.
def has_page_size_over_limit(config_str):
    units = {'': 1, 'B': 1, 'K': 1024, 'KB': 1024, 'M': 1024 ** 2, 'MB': 1024 ** 2,
             'G': 1024 ** 3, 'GB': 1024 ** 3}
    for match in re.finditer(r'\b(?:internal_page_max|leaf_page_max)=(\d+)([kKmMgG]?[bB]?)(?![\w])',
                             config_str):
        if int(match.group(1)) * units[match.group(2).upper()] > DISAGG_MAX_PAGE_SIZE:
            return True
    return False

def session_create_replace(orig_session_create, session_self, uri, config):
    testcase = WiredTigerTestCase.getCurrentTestCase()
    disagg_parameters = testcase.platform_api.getDisaggParameters()

    # This makes the logic easier.
    config_str = '' if config == None else config

    # If the test isn't creating a table (i.e., it's a column store or lsm) create it as a
    # regular (not layered) object.  Otherwise we get disagg storage from the connection defaults.
    mark_table_as_layered = (
        uri.startswith("table:")
        and 'colgroups=' not in config_str
        and 'import=' not in config_str
        and 'key_format=r' not in config_str
        and 'type=lsm' not in config_str
        and not marked_as_non_layered(uri)
    )

    if mark_table_as_layered:
        mark_as_layered(uri)
        if has_page_size_over_limit(config_str):
            skip_test('page sizes above the disagg limit are not supported in disagg storage')
        if (disagg_parameters.table_prefix == "layered"):
            WiredTigerTestCase.verbose(None, 2, f'    Replacing, old uri = "{uri}"')
            uri = replace_uri(uri)
            WiredTigerTestCase.verbose(None, 2, f'    Replacing, new uri = "{uri}"')
        else:
            WiredTigerTestCase.verbose(None, 2, f'    Replacing, old config = "{config_str}"')
            config_str += ',block_manager=disagg,type=layered'
            WiredTigerTestCase.verbose(None, 2, f'    Replacing, new config = "{config_str}"')

    # If this is an index create and the main table was already tagged to be layered,
    # there's nothing we can do to "fix" it.  Currently "index:foo" is hardwired to
    # link up with "table:foo", and there is not a "table:foo", only a "layered:foo".
    WiredTigerTestCase.verbose(None, 3, f'    Creating "{uri}" with config = "{config_str}"')

    # Check if log table is enabled at connection level. If it is, by default session will create a log table unless explicitly disabled in session config.
    # Skip test if it is enabled
    conn_config = testcase.conn_config
    if hasattr(conn_config, '__call__'):
        conn_config = testcase.conn_config()
    log_enabled = re.search(r'log=\(enabled(?:=true|,|\))', conn_config) is not None
    if log_enabled and 'log=(enabled=false' not in config:
        skip_test("Log tables are not supported in disagg.")

    import_enabled = config and 'import=(enabled' in config
    if import_enabled:
        skip_test("Import does not work in disagg storage")

    if uri.startswith("index:"):
        # URI is index:base_name:index_name
        last_colon = uri.rfind(':')
        base_uri = 'table:' + uri[6:last_colon]
        WiredTigerTestCase.verbose(None, 3, f'    BaseURI "{base_uri}", {last_colon}')

        testcase = WiredTigerTestCase.getCurrentTestCase()
        WiredTigerTestCase.verbose(None, 1, f'    Layered URIS: "{testcase.layered_uris}"')

        if is_layered(base_uri):
            WiredTigerTestCase.verbose(None, 3, f'    SKIPPING "{base_uri}"')
            skip_test('indices do not work in disagg storage')

    # Creating an existing table can succeed without queuing a schema change.
    should_publish = (
        disagg_parameters.schema_epochs
        and (uri.startswith("layered:") or mark_table_as_layered)
        and not layered_table_exists(session_self, uri)
    )

    ret = orig_session_create(session_self, uri, config_str)

    if should_publish:
        publish_then_advance_stable_epoch(session_self, uri)
    return ret

# Called to replace Session.drop
def session_drop_replace(orig_session_drop, session_self, uri, config):
    testcase = WiredTigerTestCase.getCurrentTestCase()
    disagg_parameters = testcase.platform_api.getDisaggParameters()

    # A forced drop of a missing table has nothing to publish.
    # Check the URI too as unrelated objects can share a layered table's name.
    should_publish = (
        disagg_parameters.schema_epochs
        and (uri.startswith("layered:") or uri in testcase.layered_uris)
        and layered_table_exists(session_self, uri)
    )

    if uri.startswith("table:"):
        uri = replace_uri(uri)
    ret = orig_session_drop(session_self, uri, config)

    if should_publish:
        publish_then_advance_stable_epoch(session_self, uri)
    return ret

# Called to replace Session.open_cursor.  We skip calls that do backup
# as that is not yet supported in disaggregated storage.
def session_open_cursor_replace(orig_session_open_cursor, session_self, uri, dupcursor, config):
    if uri != None:
        if uri.startswith("backup:"):
            skip_test("backup on disagg tables not yet implemented")
        elif uri.startswith("log:"):
            skip_test("log cursors not implemented in disagg")
        if is_layered(uri) and config != None:
            if 'bulk' in config:
                skip_test("bulk on layered tables not implemented")
            elif 'checkpoint=' in config:
                skip_test("checkpoint cursors on layered tables not implemented")
    uri = replace_uri(uri)
    return orig_session_open_cursor(session_self, uri, dupcursor, config)

# Called to replace Session.salvage
def session_salvage_replace(orig_session_salvage, session_self, uri, config):
    # FIXME-WT-14740: Re-enable salvage once implemented.
    skip_test("salvage on disagg tables not yet implemented")

# Called to replace Session.truncate.
def session_truncate_replace(orig_session_truncate, session_self, uri, start, stop, config):
    if (uri != None):
        uri = replace_uri(uri)
    return orig_session_truncate(session_self, uri, start, stop, config)

# Called to replace Session.verify
def session_verify_replace(orig_session_verify, session_self, uri, config):
    uri = replace_uri(uri)
    return orig_session_verify(session_self, uri, config)

# Every hook file must have one or more classes descended from WiredTigerHook
# This is where the hook functions are 'hooked' to API methods.
class DisaggHookCreator(wthooks.WiredTigerHookCreator):
    def __init__(self, arg=0):
        # Caller can specify an optional command-line argument.  We're not using it
        # now, but this is where it would show up.

        # Override some platform APIs
        self.platform_api = DisaggPlatformAPI(arg)

    # Determine whether a test should be skipped, if it should also return the reason for skipping.
    # Some features aren't supported with disagg storage currently. If they exist in
    # the test name (or scenario name) skip the test.
    def should_skip(self, test) -> (bool, str):
        skip_categories = [
            ("disagg",               "Disagg tests already turn on the proper stuff"),
            ("inmem",                "In memory tests don't make sense with disagg storage"),
            ("layered",              "Layered tests already turn on the proper stuff"),
            ("live_restore",         "Live restore is not supported with disagg storage"),
            ("lsm",                  "LSM is not supported with tiering"),
            ("modify_smoke_recover", "Copying WT dir doesn't copy the PALite directory"),
            ("rollback_to_stable",   "Rollback to stable is not needed at startup"),
            ("test_backup",          "Can't backup a disagg table"),
            ("test_compact",         "Can't compact a disagg table"),
            ("test_config_json",     "Disagg hook's create function can't handle a json config string"),
            ("test_cursor_big",      "Cursor caching verified with stats"),
            ("test_cursor_bound",    "Can't use cursor bounds with a disagg table"),
            ("test_import",          "Can't import a disagg table"),
            ("test_salvage",         "Salvage is not currently supported for disagg"), # FIXME-WT-14740
        ]

        for (skip_string, skip_reason) in skip_categories:
            if skip_string in str(test):
                return (True, skip_reason)

        return (False, None)

    # Skip tests that won't work on disagg cursors
    def register_skipped_tests(self, tests):
        for t in tests:
            (should_skip, skip_reason) = self.should_skip(t)
            if should_skip:
                wttest.register_skipped_test(t, "disagg", skip_reason)

    def get_platform_api(self):
        return self.platform_api

    def has_param(self, param):
        return self.platform_api.params.get(param) == 'true'

    def setup_hooks(self):
        orig_session_alter = self.Session['alter']
        self.Session['alter'] =  (wthooks.HOOK_REPLACE, lambda s, uri, config=None:
            session_alter_replace(orig_session_alter, s, uri, config))

        orig_session_checkpoint = self.Session['checkpoint']
        self.Session['checkpoint'] =  (wthooks.HOOK_REPLACE, lambda s, config=None:
            session_checkpoint_replace(orig_session_checkpoint, s, config))

        orig_session_compact = self.Session['compact']
        self.Session['compact'] =  (wthooks.HOOK_REPLACE, lambda s, uri, config=None:
          session_compact_replace(orig_session_compact, s, uri, config))

        orig_session_create = self.Session['create']
        self.Session['create'] =  (wthooks.HOOK_REPLACE, lambda s, uri, config=None:
          session_create_replace(orig_session_create, s, uri, config))

        orig_session_drop = self.Session['drop']
        self.Session['drop'] =  (wthooks.HOOK_REPLACE, lambda s, uri, config=None:
          session_drop_replace(orig_session_drop, s, uri, config))

        orig_session_open_cursor = self.Session['open_cursor']
        self.Session['open_cursor'] = (wthooks.HOOK_REPLACE, lambda s, uri, todup=None, config=None:
          session_open_cursor_replace(orig_session_open_cursor, s, uri, todup, config))

        orig_session_salvage = self.Session['salvage']
        self.Session['salvage'] = (wthooks.HOOK_REPLACE, lambda s, uri, config=None:
          session_salvage_replace(orig_session_salvage, s, uri, config))

        orig_session_truncate = self.Session['truncate']
        self.Session['truncate'] = (wthooks.HOOK_REPLACE, lambda s, uri, start=None, stop=None, config=None:
          session_truncate_replace(orig_session_truncate, s, uri, start, stop, config))

        orig_session_verify = self.Session['verify']
        self.Session['verify'] = (wthooks.HOOK_REPLACE, lambda s, uri, config=None:
          session_verify_replace(orig_session_verify, s, uri, config))

        orig_wiredtiger_open = self.wiredtiger['wiredtiger_open']
        self.wiredtiger['wiredtiger_open'] = (wthooks.HOOK_REPLACE, lambda homedir, config:
                                              wiredtiger_open_replace(orig_wiredtiger_open, homedir, config))

# Strip matching parens, which act as a quoting mechanism.
def strip_matching_parens(s):
    if len(s) >= 2:
        if s[0] == '(' and s[-1] == ')':
            s = s[1:-1]
    return s

def config_split(config):
    pos = config.index('=')
    if pos >= 0:
        left = config[:pos]
        right = config[pos+1:]
    else:
        left = config
        right = ''
    return [left, strip_matching_parens(right)]

# Override some platform APIs for this hook.
class DisaggPlatformAPI(wthooks.WiredTigerHookPlatformAPI):
    def __init__(self, arg=None):
        params = []

        # We allow multiple parameters via
        #  run.py --hook \
        #    'disagg=(param1=value1,param2=value2)'
        #
        # and that should appear as two parameters to the disagg hook.
        if arg:
            arg = strip_matching_parens(arg)
            # Note: this regular expression does not handle arbitrary nesting of parens
            config_list = re.split(r",(?=(?:[^(]*[(][^)]*[)])*[^)]*$)", arg)
            params = [config_split(config) for config in config_list]

        import wttest
        #wttest.WiredTigerTestCase.tty('Disagg hook params={}'.format(params))

        self.disagg_config = ''
        self.disagg_key_provider= None
        self.disagg_page_log = None
        self.disagg_role = 'leader'
        self.schema_epochs = False
        self.table_prefix = 'layered'

        for param_key, param_value in params:
            if param_key == 'config':
                self.disagg_config = param_value
            elif param_key == 'key_provider':
                self.disagg_key_provider = param_value
            elif param_key == 'page_log':
                self.disagg_page_log = param_value
            elif param_key == 'schema_epochs':
                if param_value not in ('true', 'false'):
                    raise ValueError(
                        f"hook_disagg: schema_epochs must be 'true' or 'false', got {param_value!r}")
                self.schema_epochs = param_value == 'true'
            elif param_key == 'role':
                self.disagg_role = param_value
            elif param_key == 'table_prefix':
                self.table_prefix = param_value
            else:
                raise Exception('hook_disagg: unknown parameter {}'.format(param_key))
        self.params = dict(params)

    def setUp(self, testcase):
        # Keep a set of table uris on the test case that we have
        # decided to make into layered tables.  We make the decision
        # when Session.create is called, but in other APIs, we don't have
        # the same information available. This set would probably be more
        # logical to put on the connection, but when we reopen a connection,
        # we won't get the same Python object, so we would lose the set.
        #
        # We also allow a set of uris that we never want to be layered.
        # Tests can add to this list.
        #
        # FIXME-WT-16920: When there are multiple connections on multiple home directories,
        # this may break down.  If we want a more precise accounting, we can associate the
        # uris with the home directory used.
        testcase.layered_uris = set()
        testcase.non_layered_uris = set()

    def tearDown(self, testcase):
        if len(testcase.layered_uris) > 0:
            testcase.pr(f'>>>>layered tables: {testcase.layered_uris}<<<<<')

    def tableExists(self, name):
        # FIXME-WT-16918: for PALite will need to rummage in kv_home files.
        return False

    def initialFileName(self, uri):
        # FIXME-WT-15064: there really isn't an equivalent
        # return 'kv_home/data.mdb'
        return None

    def getDisaggParameters(self):
        result = wthooks.DisaggParameters()
        result.config = self.disagg_config
        result.role = self.disagg_role
        result.page_log = self.disagg_page_log if self.disagg_page_log else WiredTigerTestCase.vars().page_log
        result.schema_epochs = self.schema_epochs
        result.table_prefix = self.table_prefix
        result.key_provider = self.disagg_key_provider
        return result

# Every hook file must have a top level initialize function,
# returning a list of WiredTigerHook objects.
def initialize(arg):
    return [DisaggHookCreator(arg)]
