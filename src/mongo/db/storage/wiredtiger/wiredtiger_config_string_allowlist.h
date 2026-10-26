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
