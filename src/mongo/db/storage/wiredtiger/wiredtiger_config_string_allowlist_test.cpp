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
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_record_store.h"
#include "mongo/idl/server_parameter_test_util.h"
#include "mongo/unittest/unittest.h"

#include <array>
#include <string>
#include <string_view>

namespace mongo::wiredtiger_config_validation {
namespace {
using namespace std::literals::string_view_literals;

class TestCommandsEnabledGuard {
public:
    explicit TestCommandsEnabledGuard(bool enabled) : _previous(getTestCommandsEnabled()) {
        setTestCommandsEnabled(enabled);
    }
    ~TestCommandsEnabledGuard() {
        setTestCommandsEnabled(_previous);
    }

private:
    bool _previous;
};

class WiredTigerConfigStringAllowlistTest : public unittest::Test {
protected:
    TestCommandsEnabledGuard _testCommands{false};
};

constexpr std::array kAllTypes = {Type::kTable, Type::kConnection};

TEST_F(WiredTigerConfigStringAllowlistTest, EmptyConfigIsAllowed) {
    for (auto type : kAllTypes) {
        ASSERT_OK(validateConfigString(type, ""));
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, TableAllowsListedKeys) {
    ASSERT_OK(validateConfigString(
        Type::kTable,
        "block_allocation=best,block_compressor=zstd,internal_page_max=16k,leaf_key_max=2k,"
        "leaf_page_max=32k,memory_page_max=10MB,prefix_compression=true,"
        "prefix_compression_min=4,type=file"));
}

TEST_F(WiredTigerConfigStringAllowlistTest, TableChecksBlockCompressorValue) {
    for (auto name : {"none"sv, "snappy"sv, "zlib"sv, "zstd"sv}) {
        std::string config = "block_compressor=";
        config.append(name);
        ASSERT_OK(validateConfigString(Type::kTable, config)) << config;

        config = "block_compressor=\"";
        config.append(name);
        config += '"';
        ASSERT_OK(validateConfigString(Type::kTable, config)) << config;
    }

    ASSERT_OK(validateConfigString(Type::kTable, "block_compressor="));

    // WiredTiger resolves duplicate keys to the last value.
    ASSERT_OK(validateConfigString(Type::kTable, "block_compressor=bogus,block_compressor=zstd"));

    for (auto config : {"block_compressor=bogus"sv,
                        "block_compressor=ZSTD"sv,
                        "block_compressor=lz4"sv,
                        "block_compressor=zlib-noraw"sv,
                        "block_compressor=zstd,block_compressor=bogus"sv,
                        "block_compressor=(a=1)"sv}) {
        ASSERT_EQ(validateConfigString(Type::kTable, config), ErrorCodes::IllegalOperation)
            << config;
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, TableChecksTypeValue) {
    ASSERT_OK(validateConfigString(Type::kTable, "type=file"));

    for (auto config : {"type=\"file\""sv,
                        "type=lsm"sv,
                        "type=\"lsm\""sv,
                        "type="sv,
                        "type"sv,
                        "type=(file)"sv}) {
        ASSERT_EQ(validateConfigString(Type::kTable, config), ErrorCodes::IllegalOperation)
            << config;
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, TableRejectsUnlistedKeys) {
    for (auto config : {"source=\"file:foo.wt\""sv,
                        "import=(enabled=true)"sv,
                        "dictionary=10"sv,
                        "columns=(a,b)"sv,
                        "block_manager=default"sv,
                        "app_metadata=(formatVersion=1)"sv,
                        "encryption=(name=none)"sv,
                        "checksum=off"sv,
                        "key_format=u"sv,
                        "value_format=u"sv,
                        "log=(enabled=false)"sv,
                        "split_pct=90"sv,
                        "tiered_storage=(name=none)"sv}) {
        ASSERT_EQ(validateConfigString(Type::kTable, config), ErrorCodes::IllegalOperation)
            << config;
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, ErrorNamesEveryRejectedKey) {
    auto status =
        validateConfigString(Type::kTable, "dictionary=1,block_compressor=zstd,columns=(a)");
    ASSERT_EQ(status, ErrorCodes::IllegalOperation);
    ASSERT_STRING_CONTAINS(status.reason(), "dictionary");
    ASSERT_STRING_CONTAINS(status.reason(), "columns");
    ASSERT_STRING_OMITS(status.reason(), "block_compressor");
}

TEST_F(WiredTigerConfigStringAllowlistTest, AlternateSpellingsOfARejectedKeyAreRejected) {
    for (auto config : {" source = \"file:foo.wt\" "sv,
                        "\"source\"=\"file:foo.wt\""sv,
                        "source:\"file:foo.wt\""sv,
                        "block_compressor=zstd,source=\"file:foo.wt\""sv,
                        "block_compressor=zstd,\n\tsource=\"file:foo.wt\""sv,
                        "(source=\"file:foo.wt\")"sv,
                        "import=[enabled=true]"sv,
                        "import={enabled=true}"sv}) {
        auto status = validateConfigString(Type::kTable, config);
        ASSERT_NOT_OK(status) << config;
        if (status != ErrorCodes::IllegalOperation) {
            // WiredTiger rejects the spellings it cannot parse before the allowlist runs.
            ASSERT_EQ(status, ErrorCodes::BadValue) << config;
        }
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, AlternateSpellingsOfAnAllowedKeyAreAllowed) {
    for (auto config : {" block_compressor = zstd "sv,
                        "\"block_compressor\"=zstd"sv,
                        "block_compressor:zstd"sv,
                        "block_compressor=snappy,block_compressor=zstd"sv}) {
        ASSERT_OK(validateConfigString(Type::kTable, config)) << config;
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, DottedKeysAreRejected) {
    ASSERT_NOT_OK(validateConfigString(Type::kTable, "import.enabled=true"));
    ASSERT_NOT_OK(validateConfigString(Type::kConnection, "eviction.threads_min=4"));
    ASSERT_NOT_OK(validateConfigString(Type::kConnection, "\"eviction.threads_min\"=4"));
}

TEST_F(WiredTigerConfigStringAllowlistTest, ConnectionAllowsListedKeys) {
    ASSERT_OK(validateConfigString(
        Type::kConnection,
        "builtin_extension_config=(zlib=(compression_level=2)),cache_cursors=false,"
        "cache_size=1G,cache_max_wait_ms=10,cache_overhead=8,"
        "eviction=(cache_tolerance_for_app_eviction=25,legacy_page_visit_strategy=true,"
        "prefer_scrub_eviction=true,threads_min=2,threads_max=4),"
        "eviction_target=80,eviction_trigger=95,"
        "eviction_dirty_target=5,eviction_dirty_trigger=20,eviction_updates_target=2,"
        "eviction_updates_trigger=10,eviction_checkpoint_target=1,"
        "checkpoint=(wait=20),session_max=64000,"
        "file_manager=(close_handle_minimum=100,close_idle_time=10,close_scan_interval=5),"
        "heuristic_controls=[checkpoint_cleanup_obsolete_tw_pages_dirty_max=100000,"
        "eviction_obsolete_tw_pages_dirty_max=10000,obsolete_tw_btree_max=100000],"
        "io_capacity=(total=1MB),log=(compressor=zstd),statistics=[fast],"
        "statistics_log=(wait=10),verbose=[checkpoint:1]"));
}

TEST_F(WiredTigerConfigStringAllowlistTest, ConnectionRejectsOtherLogKeys) {
    for (auto config : {"log=(enabled=false)"sv, "log=(path=journal)"sv, "log=(remove=true)"sv}) {
        ASSERT_EQ(validateConfigString(Type::kConnection, config), ErrorCodes::IllegalOperation)
            << config;
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, ConnectionRejectsUnlistedSubKeysOfAllowedStructs) {
    auto status = validateConfigString(
        Type::kConnection, "eviction=(threads_min=2,app_eviction_min_cache_fill_ratio=10)");
    ASSERT_EQ(status, ErrorCodes::IllegalOperation);
    ASSERT_STRING_CONTAINS(status.reason(), "eviction.app_eviction_min_cache_fill_ratio");
    ASSERT_STRING_OMITS(status.reason(), "threads_min");

    ASSERT_EQ(validateConfigString(Type::kConnection, "io_capacity=(chunk_cache=1MB)"),
              ErrorCodes::IllegalOperation);
}

TEST_F(WiredTigerConfigStringAllowlistTest, MalformedNestedStructsAreRejected) {
    // WiredTiger does not validate the contents of string-typed options, so a malformed nested
    // struct reaches our parser. It must be rejected instead of aborting the process.
    for (auto config : {"builtin_extension_config=(zlib=(compression_level=2=3))"sv,
                        "builtin_extension_config=(zlib=2=3)"sv}) {
        ASSERT_EQ(validateConfigString(Type::kConnection, config), ErrorCodes::BadValue) << config;
    }

    // A parse failure must not let a key past the allowlist, regardless of where the malformed
    // struct appears.
    ASSERT_NOT_OK(validateConfigString(
        Type::kConnection,
        "history_store=(file_max=1GB),builtin_extension_config=(zlib=(compression_level=2=3))"));
    ASSERT_NOT_OK(validateConfigString(
        Type::kConnection,
        "builtin_extension_config=(zlib=(compression_level=2=3)),history_store=(file_max=1GB)"));

    // A key after the malformed part of the same nested struct must not be accepted either.
    ASSERT_NOT_OK(validateConfigString(
        Type::kConnection,
        "builtin_extension_config=(zlib=(compression_level=2=3),unknown=(x=1))"));
}

TEST_F(WiredTigerConfigStringAllowlistTest, ConnectionRejectsUnlistedKeys) {
    for (auto config : {"history_store=(file_max=1GB)"sv,
                        "operation_tracking=(enabled=true,path=\"/tmp\")"sv,
                        "load_control=(enable=true)"sv,
                        "debug_mode=(corruption_abort=false)"sv,
                        "generation_drain_timeout_ms=1"sv,
                        "extensions=[/tmp/foo.so]"sv,
                        "config_base=false"sv,
                        "in_memory=true"sv,
                        "readonly=true"sv,
                        "salvage=true"sv}) {
        ASSERT_EQ(validateConfigString(Type::kConnection, config), ErrorCodes::IllegalOperation)
            << config;
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, ServerOnlyKeysAreRejected) {
    ASSERT_EQ(validateConfigString(Type::kTable, "leaf_value_max=1MB"),
              ErrorCodes::IllegalOperation);
    // 'disaggregated' is set by the server and is never accepted from user input.
    ASSERT_NOT_OK(validateConfigString(Type::kTable, "disaggregated=(storage_tier=cold)"));
}

TEST_F(WiredTigerConfigStringAllowlistTest, TestOnlyKeysRequireTestCommands) {
    ASSERT_EQ(validateConfigString(Type::kTable, "split_pct=90"), ErrorCodes::IllegalOperation);
    ASSERT_EQ(validateConfigString(Type::kConnection, "debug_mode=(table_logging=true)"),
              ErrorCodes::IllegalOperation);

    TestCommandsEnabledGuard testCommands{true};
    ASSERT_OK(validateConfigString(Type::kTable, "split_pct=90"));
    ASSERT_OK(validateConfigString(Type::kConnection, "debug_mode=(table_logging=true)"));
    ASSERT_OK(validateConfigString(Type::kConnection, "log=(file_max=100K)"));

    // Enabling test commands only adds the test-only keys.
    ASSERT_EQ(validateConfigString(Type::kTable, "source=\"file:foo.wt\""),
              ErrorCodes::IllegalOperation);
    ASSERT_EQ(validateConfigString(Type::kConnection, "in_memory=true"),
              ErrorCodes::IllegalOperation);
}

TEST_F(WiredTigerConfigStringAllowlistTest, InvalidConfigStringsAreRejected) {
    for (auto type : kAllTypes) {
        ASSERT_NOT_OK(validateConfigString(type, "not_a_wiredtiger_option=1"));
        ASSERT_NOT_OK(validateConfigString(type, "block_compressor=("));
        ASSERT_NOT_OK(validateConfigString(type, "cache_size=\"1G"));
    }
}

TEST_F(WiredTigerConfigStringAllowlistTest, EmbeddedNullIsRejected) {
    std::string config = "block_compressor=zstd";
    config += '\0';
    config += ",source=\"file:foo.wt\"";
    ASSERT_EQ(validateConfigString(Type::kTable, config), ErrorCodes::FailedToParse);
}

TEST_F(WiredTigerConfigStringAllowlistTest, DisablingSecureHandlingSkipsIt) {
    RAIIServerParameterControllerForTest disabled{"wiredTigerDisableSecureConfigStringHandling",
                                                  true};
    ASSERT_OK(validateConfigString(Type::kTable, "dictionary=10"));
    ASSERT_OK(validateConfigString(Type::kConnection, "in_memory=true"));
    ASSERT_OK(validateConfigString(Type::kTable, "block_compressor=bogus,type=lsm"));
}

TEST_F(WiredTigerConfigStringAllowlistTest, ChecksEveryConfigStringFieldOfStorageEngineOptions) {
    // The storage engine factories validate the string that parseOptionsField builds from every
    // 'configString' field.
    auto config = WiredTigerRecordStore::parseOptionsField(BSON("configString"
                                                                << "block_compressor=zstd"
                                                                << "configString"
                                                                << "dictionary=10"));
    ASSERT_OK(config.getStatus());
    ASSERT_EQ(validateConfigString(Type::kTable, config.getValue()), ErrorCodes::IllegalOperation);

    config = WiredTigerRecordStore::parseOptionsField(BSON("configString"
                                                           << "block_compressor=zstd"));
    ASSERT_OK(config.getStatus());
    ASSERT_OK(validateConfigString(Type::kTable, config.getValue()));
}

}  // namespace
}  // namespace mongo::wiredtiger_config_validation
