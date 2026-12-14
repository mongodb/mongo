/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <catch2/catch.hpp>
#include "wrappers/connection_wrapper.h"

SCENARIO("loading a compressor extension makes it available to the connection", "[compressor]")
{
    GIVEN("an open WiredTiger connection")
    {
        connection_wrapper conn("WT_TEST.load_compressor_extension");
        auto *wt_conn = conn.get_wt_connection();

        WHEN("loading a compressor module")
        {
            auto ret = wt_conn->load_extension(wt_conn, NOP_COMPRESSOR_EXTENSION, nullptr);
            REQUIRE(ret == 0);

            THEN("a table can be created using the compressor")
            {
                auto *session = &conn.create_session()->iface;

                ret = session->create(
                  session, "table:nop", "key_format=S,value_format=S,block_compressor=nop");

                REQUIRE(ret == 0);
            }
        }
    }
}
