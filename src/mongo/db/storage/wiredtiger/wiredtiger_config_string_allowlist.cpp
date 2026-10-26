/**
 *    Copyright (C) 2026-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

#include "mongo/db/storage/wiredtiger/wiredtiger_config_string_allowlist.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_error_util.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_global_options_gen.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_util.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <vector>

#include <wiredtiger.h>

#include <fmt/format.h>
#include <fmt/ranges.h>

namespace mongo::wiredtiger_config_validation {
namespace {
using namespace std::literals::string_view_literals;

// Compressors MongoDB supports. WiredTiger may register others, such as aliases.
constexpr std::array kSupportedCompressors = {
    "none"sv,
    "snappy"sv,
    "zlib"sv,
    "zstd"sv,
};

// Each entry is a full key path such as 'eviction.threads_min', and allows that key and everything
// nested below it. Prefer sub-keys over whole structs, which also allow sub-keys WiredTiger adds.

constexpr std::array kTableKeys = {
    "block_allocation"sv,
    "block_compressor"sv,
    "internal_page_max"sv,
    "leaf_key_max"sv,
    "leaf_page_max"sv,
    "memory_page_max"sv,
    "prefix_compression"sv,
    "prefix_compression_min"sv,
    "type"sv,
};

constexpr std::array kTableTestOnlyKeys = {
    "allocation_size"sv,
    "app_metadata"sv,
    "split_pct"sv,
};

constexpr std::array kConnectionKeys = {
    "builtin_extension_config.zlib.compression_level"sv,
    "cache_cursors"sv,
    "cache_max_wait_ms"sv,
    "cache_overhead"sv,
    "cache_size"sv,
    "checkpoint.wait"sv,
    "eviction.cache_tolerance_for_app_eviction"sv,
    "eviction.legacy_page_visit_strategy"sv,
    "eviction.prefer_scrub_eviction"sv,
    "eviction.threads_max"sv,
    "eviction.threads_min"sv,
    "eviction_checkpoint_target"sv,
    "eviction_dirty_target"sv,
    "eviction_dirty_trigger"sv,
    "eviction_target"sv,
    "eviction_trigger"sv,
    "eviction_updates_target"sv,
    "eviction_updates_trigger"sv,
    "file_manager.close_handle_minimum"sv,
    "file_manager.close_idle_time"sv,
    "file_manager.close_scan_interval"sv,
    "heuristic_controls.checkpoint_cleanup_obsolete_tw_pages_dirty_max"sv,
    "heuristic_controls.eviction_obsolete_tw_pages_dirty_max"sv,
    "heuristic_controls.obsolete_tw_btree_max"sv,
    "io_capacity.total"sv,
    "log.compressor"sv,
    "session_max"sv,
    "statistics"sv,
    "statistics_log"sv,
    "verbose"sv,
};

constexpr std::array kConnectionTestOnlyKeys = {
    "cache_stuck_timeout_ms"sv,
    "checkpoint.log_size"sv,
    "debug_mode"sv,
    "extra_diagnostics"sv,
    "file_extend"sv,
    "log"sv,
    "timing_stress_for_test"sv,
};

struct AllowedKeys {
    std::span<const std::string_view> keys;
    std::span<const std::string_view> testOnlyKeys;
};

AllowedKeys allowedKeysFor(Type type) {
    switch (type) {
        case Type::kTable:
            return {kTableKeys, kTableTestOnlyKeys};
        case Type::kConnection:
            return {kConnectionKeys, kConnectionTestOnlyKeys};
    }
    MONGO_UNREACHABLE;
}

const char* wiredTigerMethodFor(Type type) {
    switch (type) {
        case Type::kTable:
            return "WT_SESSION.create";
        case Type::kConnection:
            // WT_CONNECTION::reconfigure accepts a subset of these keys and checks its own config,
            // so validating against wiredtiger_open covers both.
            return "wiredtiger_open";
    }
    MONGO_UNREACHABLE;
}

// Whether 'entry' allows 'path', i.e. 'path' is 'entry' or nested below it.
bool covers(std::string_view entry, std::string_view path) {
    return path.starts_with(entry) && (path.size() == entry.size() || path[entry.size()] == '.');
}

// Whether 'path' is a struct that 'entry' is nested below.
bool isAncestorOf(std::string_view path, std::string_view entry) {
    return entry.size() > path.size() && entry.starts_with(path) && entry[path.size()] == '.';
}

Status validateWithWiredTiger(Type type, const std::string& config) {
    StringSet errors;
    WiredTigerUtil::ErrorAccumulator eventHandler(&errors);
    Status status =
        wtRCToStatus(wiredtiger_config_validate(
                         nullptr, &eventHandler, wiredTigerMethodFor(type), config.c_str()),
                     nullptr);
    if (status.isOK()) {
        return status;
    }

    StringBuilder errorMsg;
    errorMsg << status.reason();
    for (const std::string& error : errors) {
        errorMsg << ". " << error;
    }
    errorMsg << ".";
    return status.withReason(errorMsg.stringData());
}

// An empty block_compressor means no compression.
Status checkBlockCompressor(const WiredTigerConfigParser& parser) {
    WT_CONFIG_ITEM compressor;
    if (parser.get("block_compressor", &compressor) != 0 || compressor.len == 0) {
        return Status::OK();
    }

    if (compressor.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_ID &&
        compressor.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRING) {
        return {ErrorCodes::IllegalOperation,
                "Configuration of the WiredTiger 'block_compressor' option is not supported."};
    }

    if (!isSupportedCompressor(std::string_view(compressor.str, compressor.len))) {
        return {ErrorCodes::IllegalOperation,
                "Configuration of the WiredTiger 'block_compressor' option is not supported."};
    }

    return Status::OK();
}

/**
 * Appends to 'rejected' the full path of each key in 'parser' that 'allowed' does not cover.
 */
Status collectRejectedKeys(WiredTigerConfigParser& parser,
                           const std::string& prefix,
                           const std::vector<std::string_view>& allowed,
                           std::vector<std::string>& rejected) {
    WT_CONFIG_ITEM key;
    WT_CONFIG_ITEM value;
    int ret;
    while ((ret = parser.next(&key, &value)) == 0) {
        std::string path = prefix + std::string(key.str, key.len);

        if (key.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_ID &&
            key.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRING) {
            rejected.push_back(std::move(path));
            continue;
        }

        if (std::any_of(
                allowed.begin(), allowed.end(), [&](auto entry) { return covers(entry, path); })) {
            continue;
        }

        if (value.type == WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRUCT &&
            std::any_of(allowed.begin(), allowed.end(), [&](auto entry) {
                return isAncestorOf(path, entry);
            })) {
            WiredTigerConfigParser nested(value);
            if (auto status = collectRejectedKeys(nested, path + ".", allowed, rejected);
                !status.isOK()) {
                return status;
            }
            continue;
        }

        rejected.push_back(std::move(path));
    }
    // wiredtiger_config_validate does not parse the contents of string-typed options such as
    // 'builtin_extension_config', so a nested struct can still be malformed here.
    if (ret != WT_NOTFOUND) {
        return wtRCToStatus(ret, nullptr);
    }
    return Status::OK();
}

}  // namespace

Status checkConfigStringKeys(WiredTigerConfigParser& parser, Type type) {
    auto allowedKeys = allowedKeysFor(type);
    std::vector<std::string_view> allowed(allowedKeys.keys.begin(), allowedKeys.keys.end());
    if (getTestCommandsEnabled()) {
        allowed.insert(
            allowed.end(), allowedKeys.testOnlyKeys.begin(), allowedKeys.testOnlyKeys.end());
    }

    std::vector<std::string> rejected;
    if (auto status = collectRejectedKeys(parser, "", allowed, rejected); !status.isOK()) {
        return status;
    }
    if (!rejected.empty()) {
        return {ErrorCodes::IllegalOperation,
                fmt::format("Configuring the following WiredTiger options is not supported: {}",
                            fmt::join(rejected, ", "))};
    }
    return Status::OK();
}

Status checkFormatKeys(std::string_view config) {
    if (gWiredTigerDisableSecureConfigStringHandling.load()) {
        return Status::OK();
    }

    std::string configStr{config};
    WiredTigerConfigParser parser(configStr);
    WT_CONFIG_ITEM formatItem;
    if (parser.get("key_format", &formatItem) == 0 ||
        parser.get("value_format", &formatItem) == 0) {
        return {ErrorCodes::IllegalOperation,
                "Configuration of the WiredTiger 'key_format' or 'value_format' option is not "
                "supported"};
    }
    return Status::OK();
}

bool isSupportedCompressor(std::string_view name) {
    return std::find(kSupportedCompressors.begin(), kSupportedCompressors.end(), name) !=
        kSupportedCompressors.end();
}

Status checkTableType(const WiredTigerConfigParser& parser) {
    WT_CONFIG_ITEM type;
    if (parser.get("type", &type) != 0) {
        return Status::OK();
    }

    if (type.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_ID ||
        std::string_view(type.str, type.len) != "file") {
        return {ErrorCodes::IllegalOperation,
                "Configuration of the WiredTiger 'type' option is not supported."};
    }

    return Status::OK();
}

Status validateConfigString(Type type, std::string_view config) {
    if (gWiredTigerDisableSecureConfigStringHandling.load()) {
        return Status::OK();
    }

    if (config.find('\0') != std::string_view::npos) {
        return {ErrorCodes::FailedToParse,
                "WiredTiger configuration strings cannot contain embedded null characters"};
    }

    std::string configStr{config};
    WiredTigerConfigParser parser(configStr);
    if (auto status = checkConfigStringKeys(parser, type); !status.isOK()) {
        return status;
    }

    if (type == Type::kTable) {
        if (auto status = checkTableType(parser); !status.isOK()) {
            return status;
        }
        if (auto status = checkBlockCompressor(parser); !status.isOK()) {
            return status;
        }
    }

    if (auto status = validateWithWiredTiger(type, configStr); !status.isOK()) {
        return status;
    }

    return Status::OK();
}

}  // namespace mongo::wiredtiger_config_validation
