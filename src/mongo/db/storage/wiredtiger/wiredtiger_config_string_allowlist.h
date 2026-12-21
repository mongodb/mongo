// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/util/modules.h"

#include <string_view>

namespace mongo {

class WiredTigerConfigParser;

/**
 * Validates WiredTiger configuration strings from commands and startup options.
 *
 * Setting 'wiredTigerDisableSecureConfigStringHandling' to true turns these checks off.
 */
namespace wiredtiger_config_validation {

/**
 * What the configuration string configures.
 */
enum class Type {
    // WT_SESSION::create, for collections and indexes.
    kTable,
    // wiredtiger_open and WT_CONNECTION::reconfigure.
    kConnection,
};

/**
 * Returns an error if 'config' is not a valid WiredTiger configuration string for 'type'. Returns
 * OK if the allowlist is disabled.
 */
Status validateConfigString(Type type, std::string_view config);

/**
 * Rejects keys that are not in the allowlist for 'type'. Does not validate values or call
 * wiredtiger_config_validate.
 */
Status checkConfigStringKeys(WiredTigerConfigParser& parser, Type type);

/**
 * Rejects key_format and value_format before wiredtiger_config_validate expands their repeat
 * counts. Skipped when secure config string handling is disabled.
 */
Status checkFormatKeys(std::string_view config);

/**
 * Returns an error unless type is the unquoted 'file' or is not set.
 *
 * Not gated by wiredTigerDisableSecureConfigStringHandling.
 */
Status checkTableType(const WiredTigerConfigParser& parser);

/**
 * Case-sensitive, matching WiredTiger. The empty string is not a supported compressor.
 */
bool isSupportedCompressor(std::string_view name);

}  // namespace wiredtiger_config_validation
}  // namespace mongo
