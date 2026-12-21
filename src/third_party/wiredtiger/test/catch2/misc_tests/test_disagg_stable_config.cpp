/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>
#include "wrappers/mock_session.h"

TEST_CASE("Missing stable reconstruction requires a block manager", "[disagg_stable_config]")
{
    const auto mock = mock_session::build_test_mock_session();

    /* This config is missing block_manager. */
    const auto *config = "key_format=S,value_format=S";

    const auto ret = __ut_layered_create_missing_stable_table(
      mock->get_wt_session_impl(), "file:test_stable_config.wt_stable", nullptr, config);

    REQUIRE(ret == EINVAL);
}
