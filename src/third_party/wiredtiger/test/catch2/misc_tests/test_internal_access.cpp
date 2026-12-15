/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>

#include "wt_internal.h"
#include "../wrappers/mock_session.h"

namespace {

/* Message fragments identifying the rule that rejected a name. */
const char *const NAME_SPACE = "\"WiredTiger\" name space may not be used";
const char *const INTERNAL = "direct access to an internal table";
const char *const GROUPING = "grouping characters";
const char *const NO_PREFIX = "no colon separator";

/* The name space and internal table rules are only enforced in diagnostic builds. */
const char *
diag_only(const char *rule)
{
#ifdef HAVE_DIAGNOSTIC
    return (rule);
#else
    WT_UNUSED(rule);
    return (nullptr);
#endif
}

struct name_case {
    const char *uri;
    const char *rejected_by; /* nullptr if the name is accepted */
};

/* A session making an application API call on a disaggregated storage connection. */
class access_session {
public:
    access_session()
    {
        _session = _mock->get_wt_session_impl();
        _session->api_call_counter = 1;
        S2C(_session)->disaggregated_storage.page_log_meta = &_page_log_handle;
    }

    ~access_session()
    {
        S2C(_session)->disaggregated_storage.page_log_meta = nullptr;
    }

    WT_SESSION_IMPL *
    session()
    {
        return (_session);
    }

    void
    require(int ret, const char *rejected_by)
    {
        if (rejected_by == nullptr) {
            REQUIRE(ret == 0);
            return;
        }
        REQUIRE(ret == EINVAL);
        REQUIRE_THAT(_mock->get_last_message(), Catch::Matchers::Contains(rejected_by));
    }

    void
    check_uri(const name_case &c, bool allow_wt)
    {
        CAPTURE(c.uri, allow_wt);
        require(__wt_uri_name_check(_session, c.uri, allow_wt), c.rejected_by);
    }

private:
    std::shared_ptr<mock_session> _mock = mock_session::build_test_mock_session();
    WT_SESSION_IMPL *_session;
    WT_PAGE_LOG_HANDLE _page_log_handle{};
};

} // namespace

TEST_CASE("Internal access: application URIs", "[internal_access]")
{
    access_session s;
    const name_case c = GENERATE(values<name_case>({
      {"table:ordinary", nullptr},
      {"layered:ordinary", nullptr},
      {"file:ordinary.wt", nullptr},
      {"table:WiredTigerApp", diag_only(NAME_SPACE)},
      {"file:WiredTiger.wt", diag_only(NAME_SPACE)},
      {"file:WiredTigerHS.wt", diag_only(NAME_SPACE)},
      {"file:WiredTigerShared.wt_stable", diag_only(NAME_SPACE)},
      {"file:ordinary.wt_ingest", diag_only(INTERNAL)},
      {"file:ordinary.wt_stable", diag_only(INTERNAL)},
      /* Only the object name after at most two prefixes is checked. */
      {"colgroup:ordinary:WiredTigerGroup", diag_only(NAME_SPACE)},
      {"index:WiredTigerApp:ordinary", nullptr},
      {"colgroup:ordinary:a:b", GROUPING},
      {"table:a,b", GROUPING},
      {"table:a{b", GROUPING},
      {"ordinary", NO_PREFIX},
    }));
    s.check_uri(c, false);
}

TEST_CASE("Internal access: callers allowed to use the WiredTiger name space", "[internal_access]")
{
    access_session s;
    const name_case c = GENERATE(values<name_case>({
      {"table:WiredTigerApp", nullptr},
      {"file:WiredTiger.wt", nullptr},
      /* Shared metadata matches a stable constituent name but is not a layered constituent. */
      {"file:WiredTigerShared.wt_stable", nullptr},
      {"file:ordinary.wt_stable", diag_only(INTERNAL)},
      {"table:a,b", GROUPING},
    }));
    s.check_uri(c, true);
}

TEST_CASE("Internal access: sessions that skip the checks", "[internal_access]")
{
    access_session s;
    WT_SESSION_IMPL *session = s.session();

    SECTION("Debug sessions skip every name rule but still need a URI")
    {
        F_SET(session, WT_SESSION_DEBUG_ALLOW_INTERNAL_ACCESS);
        s.check_uri({"file:WiredTiger.wt", nullptr}, false);
        s.check_uri({"file:ordinary.wt_stable", nullptr}, false);
        s.check_uri({"table:a,b", nullptr}, false);
        s.check_uri({"ordinary", NO_PREFIX}, false);
    }

    SECTION("Nested API calls and internal sessions only check grouping characters")
    {
        if (GENERATE(true, false))
            session->api_call_counter = 2;
        else
            F_SET(session, WT_SESSION_INTERNAL);
        s.check_uri({"file:WiredTiger.wt", nullptr}, false);
        s.check_uri({"file:ordinary.wt_stable", nullptr}, false);
        s.check_uri({"table:a,b", GROUPING}, false);
    }

    SECTION("Constituent names are ordinary without disaggregated storage")
    {
        S2C(session)->disaggregated_storage.page_log_meta = nullptr;
        s.check_uri({"file:ordinary.wt_stable", nullptr}, false);
        s.check_uri({"file:WiredTiger.wt", diag_only(NAME_SPACE)}, false);
    }
}

TEST_CASE("Internal access: names that are not URIs", "[internal_access]")
{
    access_session s;
    WT_SESSION_IMPL *session = s.session();

    SECTION("Plain names are checked whole")
    {
        s.require(__wt_name_check(session, "ordinary", 8, false, false), nullptr);
        s.require(__wt_name_check(session, "WiredTigerCheckpoint", 20, false, false),
          diag_only(NAME_SPACE));
        s.require(__wt_name_check(session, "WiredTigerCheckpoint", 20, false, true), nullptr);
        s.require(
          __wt_name_check(session, "ordinary.wt_stable", 18, false, true), diag_only(INTERNAL));
        s.require(__wt_name_check(session, "a:b", 3, false, false), GROUPING);
    }

    SECTION("Only the given length is checked")
    {
        const char *config = "file:WiredTiger.wt,ignored";
        s.require(__wt_name_check(session, config, strlen("file:WiredTiger.wt"), true, false),
          diag_only(NAME_SPACE));
    }
}
