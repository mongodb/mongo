/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include <filesystem>
#include "layered_disagg_utils.h"

/*
 * create_shared_page_log --
 *     Recreate the leader and follower home directories, with the page log shared between them.
 */
void
create_shared_page_log(const std::string &leader_home, const std::string &follower_home)
{
    std::filesystem::remove_all(leader_home);
    std::filesystem::remove_all(follower_home);
    std::filesystem::create_directory(leader_home);
    std::filesystem::create_directory(follower_home);
    std::filesystem::create_directory_symlink(
      std::filesystem::absolute(leader_home) / "kv_home", follower_home + "/kv_home");
}
