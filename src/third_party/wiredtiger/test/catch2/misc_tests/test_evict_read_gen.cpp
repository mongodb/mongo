/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>

#include "wt_internal.h"
#include "wrappers/mock_session.h"

TEST_CASE("A new page's read generation never exceeds the global generation", "[evict]")
{
    WT_EVICT evict{};
    WT_PAGE page{};
    auto mock = mock_session::build_test_mock_session();
    WT_SESSION_IMPL *session = mock->get_wt_session_impl();
    S2C(session)->evict = &evict;
    evict.read_gen = 1000;

    SECTION("An older generation gives the midpoint")
    {
        evict.read_gen_oldest = 600;
        __wti_evict_read_gen_new(session, &page);
        REQUIRE(page.read_gen == 800);
    }

    SECTION("The oldest generation matches the global generation")
    {
        evict.read_gen_oldest = 1000;
        __wti_evict_read_gen_new(session, &page);
        REQUIRE(page.read_gen == 1000);
    }

    SECTION("An inflated eviction score is capped at the global generation")
    {
        evict.read_gen_oldest = 1000000;
        __wti_evict_read_gen_new(session, &page);
        REQUIRE(page.read_gen == 1000);
    }
}
