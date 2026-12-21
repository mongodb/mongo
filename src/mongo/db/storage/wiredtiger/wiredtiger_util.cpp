// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/wiredtiger/wiredtiger_util.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/rss/persistence_provider.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/storage/execution_context.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_config_string_allowlist.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_event_handler.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_global_options_gen.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_prepare_conflict.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_recovery_unit.h"
#include "mongo/otel/metrics/instrumentation/wiredtiger_metrics.h"
#include "mongo/util/pcre.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/testing_proctor.h"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <limits>
#include <string_view>
#include <utility>

#include <boost/filesystem/directory.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kWiredTiger

namespace mongo {
namespace {

// Key names for the logging subsystem setting in configuration string.
// These are used to look up keys with the WiredTigerConfigParser.
constexpr const char* kLogKeyName = "log";
constexpr const char* kLogEnabledKeyName = "enabled";

auto& cancelledCacheMetric = *MetricBuilder<Counter64>("storage.cancelledCacheEvictions");

// TODO SERVER-81069: Remove this.
MONGO_FAIL_POINT_DEFINE(allowEncryptionOptionsInCreationString);

const std::string kTableExtension = ".wt";
const std::string kWiredTigerBackupFile = "WiredTiger.backup";
const static StaticImmortal<pcre::Regex> encryptionOptsRegex(R"re(encryption=\([^\)]*\),?)re");

StatusWith<std::string> _getMetadata(WT_CURSOR* cursor, std::string_view uri) {
    std::string strUri = std::string{uri};
    cursor->set_key(cursor, strUri.c_str());
    int ret = cursor->search(cursor);
    if (ret == WT_NOTFOUND) {
        return StatusWith<std::string>(ErrorCodes::NoSuchKey,
                                       str::stream() << "Unable to find metadata for " << uri);
    } else if (ret != 0) {
        return StatusWith<std::string>(wtRCToStatus(ret, cursor->session));
    }
    const char* metadata = nullptr;
    ret = cursor->get_value(cursor, &metadata);
    if (ret != 0) {
        return StatusWith<std::string>(wtRCToStatus(ret, cursor->session));
    }
    invariant(metadata);
    return StatusWith<std::string>(metadata);
}

WT_CURSOR* _getMaybeCachedCursor(WiredTigerSession& session,
                                 const std::string& uri,
                                 uint64_t tableId) {
    WT_CURSOR* cursor = nullptr;
    try {
        cursor = session.getCachedCursor(tableId, "");
        if (!cursor) {
            cursor = session.getNewCursor(uri);
        }
    } catch (const ExceptionFor<ErrorCodes::CursorNotFound>& ex) {
        LOGV2_FATAL_NOTRACE(31293, "Cursor not found", "error"_attr = ex);
    }
    invariant(cursor);
    return cursor;
}

}  // namespace

using std::string;

std::string WiredTigerUtil::buildTableUri(std::string_view ident) {
    invariant(ident.find(kTableUriPrefix) == string::npos);
    invariant(ident::isValidIdent(ident), ident);
    return std::string{kTableUriPrefix} + std::string{ident};
}

void WiredTigerUtil::fetchTypeAndSourceURI(WiredTigerSession& session,
                                           const std::string& tableUri,
                                           std::string* type,
                                           std::string* source) {
    std::string colgroupUri = "colgroup";
    const size_t colon = tableUri.find(':');
    invariant(colon != string::npos);
    colgroupUri += tableUri.substr(colon);
    StatusWith<std::string> colgroupResult = getMetadataCreate(session, colgroupUri);
    invariant(colgroupResult.getStatus());
    WiredTigerConfigParser parser(colgroupResult.getValue());

    WT_CONFIG_ITEM typeItem;
    invariant(parser.get("type", &typeItem) == 0);
    invariant(typeItem.type == WT_CONFIG_ITEM::WT_CONFIG_ITEM_ID);
    *type = std::string(typeItem.str, typeItem.len);

    WT_CONFIG_ITEM sourceItem;
    invariant(parser.get("source", &sourceItem) == 0);
    invariant(sourceItem.type == WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRING);
    *source = std::string(sourceItem.str, sourceItem.len);
}

StatusWith<std::string> WiredTigerUtil::getMetadataCreate(WiredTigerSession& session,
                                                          std::string_view uri) {
    WT_CURSOR* cursor = _getMaybeCachedCursor(session, "metadata:create", kMetadataCreateTableId);
    ScopeGuard releaser = [&] {
        session.releaseCursor(kMetadataCreateTableId, cursor, "");
    };
    return _getMetadata(cursor, uri);
}

StatusWith<std::string> WiredTigerUtil::getMetadata(WiredTigerSession& session,
                                                    std::string_view uri) {
    WT_CURSOR* cursor = _getMaybeCachedCursor(session, "metadata:", kMetadataTableId);
    ScopeGuard releaser = [&] {
        session.releaseCursor(kMetadataTableId, cursor, "");
    };

    return _getMetadata(cursor, uri);
}

StatusWith<std::string> WiredTigerUtil::getSourceMetadata(WiredTigerSession& session,
                                                          std::string_view uri) {
    if (uri.starts_with("file:")) {
        return getMetadata(session, uri);
    }
    invariant(uri.starts_with("table:"));

    WT_CURSOR* cursor = _getMaybeCachedCursor(session, "metadata:", kMetadataTableId);
    ScopeGuard releaser = [&] {
        session.releaseCursor(kMetadataTableId, cursor, "");
    };

    // Look up the config for the single colgroup for the table
    auto colgroupUri = std::string("colgroup:") + std::string{uri.substr(strlen("table:"))};
    auto colgroupMetadata = _getMetadata(cursor, colgroupUri);
    if (!colgroupMetadata.isOK())
        return colgroupMetadata.getStatus();

    // The source field of the colgroup's config is the URI of the file backing the colgroup
    WiredTigerConfigParser parser(colgroupMetadata.getValue());
    WT_CONFIG_ITEM item;
    invariant(parser.get("source", &item) == 0);
    invariant(item.type == WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRING);

    // Get the metadata for the file
    return _getMetadata(cursor, std::string_view(item.str, item.len));
}

Status WiredTigerUtil::getApplicationMetadata(WiredTigerSession& session,
                                              std::string_view uri,
                                              BSONObjBuilder* bob) {
    StatusWith<std::string> metadataResult = getMetadata(session, uri);
    if (!metadataResult.isOK()) {
        return metadataResult.getStatus();
    }
    WiredTigerConfigParser topParser(metadataResult.getValue());
    WT_CONFIG_ITEM appMetadata;
    if (topParser.get("app_metadata", &appMetadata) != 0) {
        return Status::OK();
    }
    if (appMetadata.len == 0) {
        return Status::OK();
    }
    if (appMetadata.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRUCT) {
        return Status(ErrorCodes::FailedToParse,
                      str::stream() << "app_metadata must be a nested struct. Actual value: "
                                    << std::string_view(appMetadata.str, appMetadata.len));
    }

    WiredTigerConfigParser parser(appMetadata);
    WT_CONFIG_ITEM keyItem;
    WT_CONFIG_ITEM valueItem;
    int ret;
    StringDataSet keysSeen;
    while ((ret = parser.next(&keyItem, &valueItem)) == 0) {
        const std::string_view key(keyItem.str, keyItem.len);
        if (keysSeen.count(key)) {
            return Status(ErrorCodes::Error(50998),
                          str::stream() << "app_metadata must not contain duplicate keys. "
                                        << "Found multiple instances of key '" << key << "'.");
        }
        keysSeen.insert(key);

        switch (valueItem.type) {
            case WT_CONFIG_ITEM::WT_CONFIG_ITEM_BOOL:
                bob->appendBool(key, valueItem.val);
                break;
            case WT_CONFIG_ITEM::WT_CONFIG_ITEM_NUM:
                bob->appendNumber(key, static_cast<long long>(valueItem.val));
                break;
            default:
                bob->append(key, std::string_view(valueItem.str, valueItem.len));
                break;
        }
    }
    if (ret != WT_NOTFOUND) {
        return wtRCToStatus(ret, nullptr);
    }

    return Status::OK();
}

StatusWith<BSONObj> WiredTigerUtil::getApplicationMetadata(WiredTigerSession& session,
                                                           std::string_view uri) {
    BSONObjBuilder bob;
    Status status = getApplicationMetadata(session, uri, &bob);
    if (!status.isOK()) {
        return StatusWith<BSONObj>(status);
    }
    return StatusWith<BSONObj>(bob.obj());
}

StatusWith<int64_t> WiredTigerUtil::checkApplicationMetadataFormatVersion(
    WiredTigerSession& session,
    std::string_view uri,
    int64_t minimumVersion,
    int64_t maximumVersion) {
    StatusWith<std::string> result = getMetadata(session, uri);
    if (result == ErrorCodes::NoSuchKey) {
        return result.getStatus();
    }
    invariant(result.getStatus());

    WiredTigerConfigParser topParser(result.getValue());
    WT_CONFIG_ITEM metadata;
    if (topParser.get("app_metadata", &metadata) != 0)
        return Status(ErrorCodes::UnsupportedFormat,
                      str::stream() << "application metadata for " << uri << " is missing ");

    if (metadata.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRUCT) {
        return Status(ErrorCodes::FailedToParse,
                      str::stream()
                          << "application metadata must be enclosed in parentheses. Actual value: "
                          << std::string_view(metadata.str, metadata.len));
    }

    WiredTigerConfigParser parser(metadata);

    int64_t version = 0;
    WT_CONFIG_ITEM versionItem;
    if (parser.get("formatVersion", &versionItem) != 0) {
        // If 'formatVersion' is missing, this metadata was introduced by
        // one of the RC versions (where the format version is 1).
        version = 1;
    } else if (versionItem.type == WT_CONFIG_ITEM::WT_CONFIG_ITEM_NUM) {
        version = versionItem.val;
    } else {
        return Status(ErrorCodes::UnsupportedFormat,
                      str::stream() << "'formatVersion' in application metadata for " << uri
                                    << " must be a number. Current value: "
                                    << std::string_view(versionItem.str, versionItem.len));
    }

    if (version < minimumVersion || version > maximumVersion) {
        return Status(ErrorCodes::UnsupportedFormat,
                      str::stream() << "Application metadata for " << uri
                                    << " has unsupported format version: " << version << ".");
    }

    LOGV2_DEBUG(22428,
                2,
                "WiredTigerUtil::checkApplicationMetadataFormatVersion  uri: {uri} ok range "
                "{minimumVersion} -> {maximumVersion} current: {version}",
                "uri"_attr = uri,
                "minimumVersion"_attr = minimumVersion,
                "maximumVersion"_attr = maximumVersion,
                "version"_attr = version);

    return version;
}

// static
Status WiredTigerUtil::checkConfigStringBannedKeys(std::string_view config) {
    WiredTigerConfigParser parser(config);
    WT_CONFIG_ITEM importEnabled;
    if (parser.get("import.enabled", &importEnabled) == 0 && importEnabled.val != 0) {
        return {ErrorCodes::BadValue,
                "Enabling the WiredTiger 'import' option is not allowed in a configString"};
    }

    WT_CONFIG_ITEM source;
    if (parser.get("source", &source) == 0 && source.len != 0) {
        return {ErrorCodes::BadValue,
                "The WiredTiger 'source' option is not allowed in a configString"};
    }

    return Status::OK();
}

// static
Status WiredTigerUtil::checkTableCreationOptions(const BSONElement& configElem) {
    invariant(configElem.fieldNameStringData() == WiredTigerUtil::kConfigStringField);

    if (configElem.type() != BSONType::string) {
        return {ErrorCodes::TypeMismatch, "'configString' must be a string."};
    }

    StringSet errors;
    ErrorAccumulator eventHandler(&errors);

    std::string config = configElem.str();
    // Do NOT allow embedded null characters
    if (config.find('\0') != std::string::npos) {
        return {ErrorCodes::FailedToParse, "malformed 'configString' value."};
    }

    if (gFeatureFlagBanEncryptionOptionsInCollectionCreation
            .isEnabledUseLastLTSFCVWhenUninitialized(
                serverGlobalParams.featureCompatibility.acquireFCVSnapshot()) &&
        encryptionOptsRegex->matchView(config) &&
        MONGO_likely(!allowEncryptionOptionsInCreationString.shouldFail())) {
        return {ErrorCodes::IllegalOperation,
                "Manual configuration of encryption options as part of 'configString' is not "
                "supported"};
    }

    if (auto formatStatus = wiredtiger_config_validation::checkFormatKeys(config);
        !formatStatus.isOK()) {
        return formatStatus;
    }

    Status status = wtRCToStatus(
        wiredtiger_config_validate(nullptr, &eventHandler, "WT_SESSION.create", config.c_str()),
        nullptr);
    if (!status.isOK()) {
        StringBuilder errorMsg;
        errorMsg << status.reason();
        for (const std::string& error : errors) {
            errorMsg << ". " << error;
        }
        errorMsg << ".";
        return status.withReason(errorMsg.stringData());
    }

    // Only allow type=file (the default), which must also be unquoted.
    WiredTigerConfigParser parser(config);
    if (auto typeStatus = wiredtiger_config_validation::checkTableType(parser);
        !typeStatus.isOK()) {
        return typeStatus;
    }

    if (auto bannedKeyStatus = checkConfigStringBannedKeys(config); !bannedKeyStatus.isOK()) {
        return bannedKeyStatus;
    }

    return Status::OK();
}

// static
StatusWith<int64_t> WiredTigerUtil::getStatisticsValue(WiredTigerSession& session,
                                                       const std::string& uri,
                                                       const std::string& config,
                                                       int statisticsKey) {
    return session.with(
        [&](WT_SESSION* s) { return getStatisticsValue_DoNotUse(s, uri, config, statisticsKey); });
}

// static
StatusWith<int64_t> WiredTigerUtil::getStatisticsValue_DoNotUse(WT_SESSION* session,
                                                                const std::string& uri,
                                                                const std::string& config,
                                                                int statisticsKey) {
    invariant(session);
    WT_CURSOR* cursor = nullptr;
    const char* cursorConfig = config.empty() ? nullptr : config.c_str();
    int ret = session->open_cursor(session, uri.c_str(), nullptr, cursorConfig, &cursor);
    if (ret != 0) {
        // The numerical 'statisticsKey' can be located in the WT_STATS_* preprocessor macros in
        // wiredtiger.h.
        return StatusWith<int64_t>(wtRCToStatus(ret, session, [&]() {
            return fmt::format(
                "unable to open cursor at URI {} for statistic: {}", uri, statisticsKey);
        }));
    }
    invariant(cursor);
    ON_BLOCK_EXIT([&] { cursor->close(cursor); });

    cursor->set_key(cursor, statisticsKey);
    ret = cursor->search(cursor);
    if (ret != 0) {
        return StatusWith<int64_t>(ErrorCodes::NoSuchKey,
                                   str::stream()
                                       << "unable to find key " << statisticsKey << " at URI "
                                       << uri << ". reason: " << wiredtiger_strerror(ret));
    }

    int64_t value;
    ret = cursor->get_value(cursor, nullptr, nullptr, &value);
    if (ret != 0) {
        return StatusWith<int64_t>(ErrorCodes::BadValue,
                                   str::stream() << "unable to get value for key " << statisticsKey
                                                 << " at URI " << uri
                                                 << ". reason: " << wiredtiger_strerror(ret));
    }

    return StatusWith<int64_t>(value);
}

void WiredTigerUtil::logStorageSizeStats(WiredTigerSession& session, const std::string& tableUri) {
    // The URI reported in the log line is the on-disk file backing the b-tree, not the table URI.
    std::string type;
    std::string fileUri;
    fetchTypeAndSourceURI(session, tableUri, &type, &fileUri);

    // Read the accumulated summary directly from the on-disk file b-tree the scan traversed.
    // Reading "statistics:<table>" instead would aggregate the table's column groups and drop these
    // per-b-tree counters, so the file URI is required here.
    const std::string statsUri = "statistics:" + fileUri;
    auto stat = [&](int key) -> int64_t {
        auto sw = getStatisticsValue(session, statsUri, "statistics=(fast)", key);
        return sw.isOK() ? sw.getValue() : 0;
    };

    const int64_t leafPages = stat(WT_STAT_DSRC_BTREE_SIZE_LEAF_PAGES);
    const int64_t internalPages = stat(WT_STAT_DSRC_BTREE_SIZE_INTERNAL_PAGES);
    const int64_t overflowPages = stat(WT_STAT_DSRC_BTREE_SIZE_OVERFLOW_PAGES);
    // Pages the scan visited but could not measure because they had no on-disk image (built in
    // memory and not yet read back from disk). A non-zero value quantifies how much of the tree the
    // summary above is missing.
    const int64_t noImagePages = stat(WT_STAT_DSRC_BTREE_SIZE_NO_IMAGE_PAGES);
    const int64_t leafBytes = stat(WT_STAT_DSRC_BTREE_SIZE_LEAF_BYTES);
    const int64_t internalBytes = stat(WT_STAT_DSRC_BTREE_SIZE_INTERNAL_BYTES);
    const int64_t overflowBytes = stat(WT_STAT_DSRC_BTREE_SIZE_OVERFLOW_BYTES);
    const int64_t keyBytes = stat(WT_STAT_DSRC_BTREE_SIZE_KEY_BYTES);
    const int64_t valueBytes = stat(WT_STAT_DSRC_BTREE_SIZE_VALUE_BYTES);
    const int64_t keyCount = stat(WT_STAT_DSRC_BTREE_SIZE_KEY_COUNT);
    const int64_t valueCount = stat(WT_STAT_DSRC_BTREE_SIZE_VALUE_COUNT);
    // A visible stop on a value cell is a tombstone still occupying the leaf. Those cells are
    // excluded from key/value and reported here. schemaVersion 1 (the field absent) counted them
    // as live; 2 is this split. Bump the version if a field is dropped or a count changes meaning.
    constexpr int64_t kSizeMetricsSchemaVersion = 2;
    const int64_t deletedKeyBytes = stat(WT_STAT_DSRC_BTREE_SIZE_DELETED_KEY_BYTES);
    const int64_t deletedKeyCount = stat(WT_STAT_DSRC_BTREE_SIZE_DELETED_KEY_COUNT);
    const int64_t deletedValueBytes = stat(WT_STAT_DSRC_BTREE_SIZE_DELETED_VALUE_BYTES);
    const int64_t deletedValueCount = stat(WT_STAT_DSRC_BTREE_SIZE_DELETED_VALUE_COUNT);
    const int64_t maxLeafPage = stat(WT_STAT_DSRC_BTREE_MAXLEAFPAGE);
#if defined(WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_BUCKETS) && \
    defined(WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_CEILING)
    const int64_t histBuckets = stat(WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_BUCKETS);
    const int64_t histCeiling = stat(WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_CEILING);
#else
    const int64_t histBuckets = 0;
    const int64_t histCeiling = 0;
#endif

    const int histStatKeys[WiredTigerUtil::kLeafPageSizeHistogramMaxBuckets] = {
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_0,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_1,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_2,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_3,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_4,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_5,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_6,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_7,
        WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_8};
    std::array<int64_t, WiredTigerUtil::kLeafPageSizeHistogramMaxBuckets> bucketCounts{};
    for (int i = 0; i < WiredTigerUtil::kLeafPageSizeHistogramMaxBuckets; ++i) {
        bucketCounts[i] = stat(histStatKeys[i]);
    }
    const BSONArray histogram =
        buildLeafPageSizeHistogram(histBuckets, histCeiling, maxLeafPage, bucketCounts);

    LOGV2(12951900,
          "WiredTiger size metrics",
          "schemaVersion"_attr = kSizeMetricsSchemaVersion,
          "uri"_attr = fileUri,
          "leafPages"_attr = leafPages,
          "internalPages"_attr = internalPages,
          "overflowPages"_attr = overflowPages,
          "pagesWithoutImage"_attr = noImagePages,
          "leafBytes"_attr = leafBytes,
          "internalBytes"_attr = internalBytes,
          "overflowBytes"_attr = overflowBytes,
          "keyBytes"_attr = keyBytes,
          "valueBytes"_attr = valueBytes,
          "keyCount"_attr = keyCount,
          "valueCount"_attr = valueCount,
          "deletedKeyBytes"_attr = deletedKeyBytes,
          "deletedKeyCount"_attr = deletedKeyCount,
          "deletedValueBytes"_attr = deletedValueBytes,
          "deletedValueCount"_attr = deletedValueCount,
          "leafPageSizeHistogram"_attr = histogram);
}

BSONArray WiredTigerUtil::buildLeafPageSizeHistogram(int64_t publishedBuckets,
                                                     int64_t publishedCeiling,
                                                     int64_t maxLeafPage,
                                                     std::span<const int64_t> bucketCounts) {
    const int nBuckets =
        (publishedBuckets > 0 && publishedBuckets <= kLeafPageSizeHistogramMaxBuckets)
        ? static_cast<int>(publishedBuckets)
        : kLeafPageSizeHistogramMaxBuckets;
    const int64_t ceiling = publishedCeiling > 0 ? publishedCeiling : maxLeafPage;
    const int64_t bucketWidth = nBuckets > 1 ? ceiling / (nBuckets - 1) : 0;

    BSONArrayBuilder histogram;
    for (int i = 0; i < nBuckets; ++i) {
        BSONObjBuilder bucket(histogram.subobjStart());
        if (i + 1 < nBuckets) {
            bucket.append("maxBytes", static_cast<long long>(bucketWidth * (i + 1)));
        } else {
            bucket.append("gteBytes", static_cast<long long>(ceiling));
        }
        const int64_t count = i < static_cast<int64_t>(bucketCounts.size()) ? bucketCounts[i] : 0;
        bucket.append("count", static_cast<long long>(count));
    }
    return histogram.arr();
}

int64_t WiredTigerUtil::getIdentSize(WiredTigerSession& s, const std::string& uri) {
    StatusWith<int64_t> result = WiredTigerUtil::getStatisticsValue(
        s, "statistics:" + uri, "statistics=(size)", WT_STAT_DSRC_BLOCK_SIZE);
    const Status& status = result.getStatus();
    if (!status.isOK()) {
        // A missing file (NoSuchKey) means the ident is gone, so it contributes 0.
        if (status.code() == ErrorCodes::NoSuchKey) {
            return 0;
        }
        // ObjectIsBusy means the data handle is transiently held by a concurrent operation. We
        // treat the ident as gone.
        if (status.code() == ErrorCodes::ObjectIsBusy) {
            return 0;
        }
        uassertStatusOK(status);
    }
    return result.getValue();
}

int64_t WiredTigerUtil::getEphemeralIdentSize(WiredTigerSession& session, const std::string& uri) {
    // For ephemeral case, use cursor statistics
    const auto statsUri = "statistics:" + uri;

    // Helper function to retrieve stats and check for errors
    auto getStats = [&](int key) -> int64_t {
        auto result = getStatisticsValue(session, statsUri, "statistics=(fast)", key);
        if (!result.isOK()) {
            // A missing file (NoSuchKey) means the ident is gone, so it contributes 0.
            if (result.getStatus().code() == ErrorCodes::NoSuchKey) {
                return 0;
            }
            // ObjectIsBusy means the data handle is transiently held by a concurrent operation. We
            // treat the ident as gone.
            if (result.getStatus().code() == ErrorCodes::ObjectIsBusy) {
                return 0;
            }

            uassertStatusOK(result.getStatus());
        }
        return result.getValue();
    };

    auto inserts = getStats(WT_STAT_DSRC_CURSOR_INSERT);
    auto removes = getStats(WT_STAT_DSRC_CURSOR_REMOVE);
    auto insertBytes = getStats(WT_STAT_DSRC_CURSOR_INSERT_BYTES);

    if (inserts == 0 || removes >= inserts)
        return 0;

    // Rough approximation of index size as average entry size times number of entries.
    // May be off if key sizes change significantly over the life time of the collection,
    // but is the best we can do currrently with the statistics available.
    auto bytesPerEntry = (insertBytes + inserts - 1) / inserts;  // round up
    auto numEntries = inserts - removes;
    return numEntries * bytesPerEntry;
}

int64_t WiredTigerUtil::getIdentReuseSize(WiredTigerSession& session, const std::string& uri) {
    auto result = WiredTigerUtil::getStatisticsValue(
        session, "statistics:" + uri, "statistics=(fast)", WT_STAT_DSRC_BLOCK_REUSE_BYTES);
    uassertStatusOK(result.getStatus());
    return result.getValue();
}

int64_t WiredTigerUtil::getIdentCompactRewrittenExpectedSize(WiredTigerSession& session,
                                                             const std::string& uri) {
    auto result =
        WiredTigerUtil::getStatisticsValue(session,
                                           "statistics:" + uri,
                                           "statistics=(fast)",
                                           WT_STAT_DSRC_BTREE_COMPACT_BYTES_REWRITTEN_EXPECTED);
    uassertStatusOK(result.getStatus());
    return result.getValue();
}

size_t WiredTigerUtil::getMainCacheSizeMB(double requestedCacheSizeGB,
                                          double requestedCacheSizePct) {
    invariant(!(requestedCacheSizeGB && requestedCacheSizePct));
    double cacheSizeMB;
    const double kMaxSizeCacheMB = 10 * 1000 * 1000;
    if (requestedCacheSizeGB <= 0) {
        ProcessInfo pi;
        double memSizeMB = pi.getMemSizeMB();
        double userMemSizeMB =
            std::min(WiredTigerUtil::memoryThresholdPercentage, requestedCacheSizePct) * memSizeMB;
        if (requestedCacheSizePct <= 0) {
            // Default (no size set by user).
            // Set a minimum of 256MB, otherwise use 50% of available memory over 1GB.
            cacheSizeMB = std::max((memSizeMB - 1024) * 0.5, 256.0);
        } else {
            // Percentage-based cache (cacheSizePct).
            cacheSizeMB = std::max(256.0, userMemSizeMB);
        }
    } else {
        // Size-based cache (cacheSizeGB).
        cacheSizeMB = 1024 * requestedCacheSizeGB;
    }
    if (cacheSizeMB > kMaxSizeCacheMB) {
        LOGV2(22429,
              "Requested cache size exceeds max, setting to maximum",
              "requestedMB"_attr = cacheSizeMB,
              "maximumMB"_attr = kMaxSizeCacheMB);
        cacheSizeMB = kMaxSizeCacheMB;
    }
    return static_cast<size_t>(std::floor(cacheSizeMB));
}

int32_t WiredTigerUtil::getSpillCacheSizeMB(int32_t systemMemoryMB,
                                            double pct,
                                            int32_t minMB,
                                            int32_t maxMB) {
    uassert(10698700,
            "Min spill engine cache size cannot be greater than max spill engine cache size",
            minMB <= maxMB);
    return std::clamp(static_cast<int32_t>(systemMemoryMB * pct * 0.01), minMB, maxMB);
}

logv2::LogSeverity getWTLogSeverityLevel(const BSONObj& obj) {
    const std::string field = "verbose_level_id";

    if (!obj.hasField(field)) {
        throw std::logic_error("The following field is missing: " + field);
    }

    BSONElement verbose_level_id_ele = obj[field];
    if (!verbose_level_id_ele.isNumber()) {
        throw std::logic_error("The value associated to " + field + " must be a number");
    }

    // Matching each WiredTiger verbosity level to the equivalent LOGV2 severity level.
    switch (verbose_level_id_ele.Int()) {
        case WT_VERBOSE_ERROR:
            return logv2::LogSeverity::Error();
        case WT_VERBOSE_WARNING:
            return logv2::LogSeverity::Warning();
        case WT_VERBOSE_NOTICE:
            return logv2::LogSeverity::Info();
        case WT_VERBOSE_INFO:
            return logv2::LogSeverity::Log();
        default:
            // MongoDB enables some WT debug compnonents by default. If performed a 1:1
            // translation from WT log severity levels, MongoDB would not log anything
            // below default level Log, even if a Debug message came through the message
            // handler.  To solve this, we upgrade all Debug messages to the Log level
            // to ensure they are seen.
            return logv2::LogSeverity::Log();
    }
}

logv2::LogComponent getWTLogComponent(const BSONObj& obj) {
    const std::string field = "category_id";

    if (!obj.hasField(field)) {
        throw std::logic_error("The following field is missing: " + field);
    }

    BSONElement category_id_ele = obj[field];
    if (!category_id_ele.isNumber()) {
        throw std::logic_error("The value associated to " + field + " must be a number");
    }

    switch (category_id_ele.Int()) {
        case WT_VERB_BACKUP:
            return logv2::LogComponent::kWiredTigerBackup;
        case WT_VERB_CHECKPOINT:
            return logv2::LogComponent::kWiredTigerCheckpoint;
        case WT_VERB_CHECKPOINT_CLEANUP:
            return logv2::LogComponent::kWiredTigerCheckpointCleanup;
        case WT_VERB_CHECKPOINT_PROGRESS:
            return logv2::LogComponent::kWiredTigerCheckpoint;
        case WT_VERB_COMPACT:
        case WT_VERB_COMPACT_PROGRESS:
            return logv2::LogComponent::kWiredTigerCompact;
        case WT_VERB_DISAGGREGATED_STORAGE:
            return logv2::LogComponent::kWiredTigerDisaggregatedStorage;
        case WT_VERB_EVICTION:
            return logv2::LogComponent::kWiredTigerEviction;
        case WT_VERB_FILEOPS:
            return logv2::LogComponent::kWiredTigerFileOps;
        case WT_VERB_HS:
        case WT_VERB_HS_ACTIVITY:
            return logv2::LogComponent::kWiredTigerHS;
        case WT_VERB_LIVE_RESTORE:
        case WT_VERB_LIVE_RESTORE_PROGRESS:
            return logv2::LogComponent::kWiredTigerLiveRestore;
        case WT_VERB_RECOVERY:
        case WT_VERB_RECOVERY_PROGRESS:
            return logv2::LogComponent::kWiredTigerRecovery;
        case WT_VERB_RTS:
            return logv2::LogComponent::kWiredTigerRTS;
        case WT_VERB_SALVAGE:
            return logv2::LogComponent::kWiredTigerSalvage;
        case WT_VERB_TIMESTAMP:
            return logv2::LogComponent::kWiredTigerTimestamp;
        case WT_VERB_TRANSACTION:
            return logv2::LogComponent::kWiredTigerTransaction;
        case WT_VERB_VERIFY:
            return logv2::LogComponent::kWiredTigerVerify;
        case WT_VERB_LOG:
            return logv2::LogComponent::kWiredTigerWriteLog;
        default:
            return logv2::LogComponent::kWiredTiger;
    }
}

namespace {

void logWTErrorMessage(int id, int errorCode, const std::string& message) {
    logv2::LogComponent component = logv2::LogComponent::kWiredTiger;
    logv2::DynamicAttributes attr;
    attr.add("error", errorCode);

    try {
        // Parse the WT JSON message string.
        BSONObj obj = fromjson(message);
        attr.add("message", obj);
        component = getWTLogComponent(obj);
    } catch (...) {
        // Fall back to default behaviour.
        attr.add("message", message);
    }
    LOGV2_ERROR_OPTIONS(id, logv2::LogOptions{component}, "WiredTiger error message", attr);
}

int mdb_handle_error_with_startup_suppression(WT_EVENT_HANDLER* handler,
                                              WT_SESSION* session,
                                              int errorCode,
                                              const char* message) {
    WiredTigerEventHandler* wtHandler = reinterpret_cast<WiredTigerEventHandler*>(handler);

    try {
        std::string_view sd(message);
        if (!wtHandler->wasStartupSuccessful()) {
            // During startup, storage tries different WiredTiger compatibility modes to determine
            // the state of the data files before FCV can be read. Suppress the error messages
            // regarding expected version compatibility requirements.
            if (sd.find("Version incompatibility detected:") != std::string::npos) {
                return 0;
            }

            // WT shipped with MongoDB 4.4 can read data left behind by 4.0, but cannot write 4.0
            // compatible data. Instead of forcing an upgrade on the user, it refuses to start up
            // with this error string.
            if (sd.find("WiredTiger version incompatible with current binary") !=
                std::string::npos) {
                wtHandler->setWtIncompatible();
                return 0;
            }
        }

        logWTErrorMessage(22435, errorCode, message);

        // Don't abort on WT_PANIC when repairing, as the error will be handled at a higher layer.
        if (storageGlobalParams.repair) {
            return 0;
        }
        if (errorCode == WT_PANIC) {
            LOGV2_FATAL(50853,
                        "WiredTiger panic",
                        "error"_attr = errorCode,
                        "message"_attr = std::string_view(message));
        }
    } catch (...) {
        std::terminate();
    }
    return 0;
}

int mdb_handle_error(WT_EVENT_HANDLER* handler,
                     WT_SESSION* session,
                     int errorCode,
                     const char* message) {
    try {
        logWTErrorMessage(22436, errorCode, std::string(redact(message)));

        // Don't abort on WT_PANIC when repairing, as the error will be handled at a higher layer.
        if (storageGlobalParams.repair) {
            return 0;
        }
        fassert(28558, errorCode != WT_PANIC);
    } catch (...) {
        std::terminate();
    }
    return 0;
}

int mdb_handle_message(WT_EVENT_HANDLER* handler, WT_SESSION* session, const char* message) {
    logv2::DynamicAttributes attr;
    logv2::LogSeverity severity = ::mongo::logv2::LogSeverity::Log();
    logv2::LogOptions options = ::mongo::logv2::LogOptions{MONGO_LOGV2_DEFAULT_COMPONENT};

    try {
        try {
            // Parse the WT JSON message string.
            const BSONObj obj = fromjson(message);
            severity = getWTLogSeverityLevel(obj);
            options = logv2::LogOptions{getWTLogComponent(obj)};
            attr.add("message", redact(obj));
        } catch (...) {
            // Fall back to default behaviour.
            attr.add("message", redact(message));
        }

        LOGV2_IMPL(22430, severity, options, "WiredTiger message", attr);
    } catch (...) {
        std::terminate();
    }
    return 0;
}

int mdb_handle_progress(WT_EVENT_HANDLER* handler,
                        WT_SESSION* session,
                        const char* operation,
                        uint64_t progress) {
    try {
        LOGV2(22431,
              "WiredTiger progress",
              "operation"_attr = redact(operation),
              "progress"_attr = progress);
    } catch (...) {
        std::terminate();
    }

    return 0;
}

/**
 * Defines a callback function that can be passed via a WT_EVENT_HANDLER*
 * (WT_EVENT_HANDLER::handle_general) into WT::wiredtiger_open() call.
 *
 * The void* WT_SESSION::app_private is leveraged to inject MDB state into the WT code layer.
 * Long running WT::compact operations will periodically use this callback function to check whether
 * or not to quit early and fail the WT::compact operation.
 */
int mdb_handle_general(WT_EVENT_HANDLER* handler,
                       WT_CONNECTION* wt_conn,
                       WT_SESSION* session,
                       WT_EVENT_TYPE type,
                       void* arg) {

    WiredTigerEventHandler* wtHandler = reinterpret_cast<WiredTigerEventHandler*>(handler);

    switch (type) {
        case WT_EVENT_CONN_READY: {
            wtHandler->setWtConnReady(wt_conn);
            return 0;
        }
        case WT_EVENT_CONN_CLOSE: {
            wtHandler->setWtConnNotReady();
            return 0;
        }
        case WT_EVENT_COMPACT_CHECK: {
            if (session->app_private) {
                return reinterpret_cast<OperationContext*>(session->app_private)
                           ->checkForInterruptNoAssert()
                           .isOK()
                    ? 0
                    : -1;  // Returning non-zero indicates an error to WT. The precise value is
                           // irrelevant.
            }
            return 0;
        }
        case WT_EVENT_EVICTION: {
            return WiredTigerUtil::handleWtEvictionEvent(session);
        }
        default: {
            return 0;
        }
    }
    MONGO_UNREACHABLE;
}

WT_EVENT_HANDLER defaultEventHandlers() {
    WT_EVENT_HANDLER handlers = {};
    handlers.handle_error = mdb_handle_error;
    handlers.handle_message = mdb_handle_message;
    handlers.handle_progress = mdb_handle_progress;
    handlers.handle_general = mdb_handle_general;
    return handlers;
}
}  // namespace

WiredTigerEventHandler::WiredTigerEventHandler() {
    WT_EVENT_HANDLER* handler = static_cast<WT_EVENT_HANDLER*>(this);
    invariant((void*)this == (void*)handler);

    handler->handle_error = mdb_handle_error_with_startup_suppression;
    handler->handle_message = mdb_handle_message;
    handler->handle_progress = mdb_handle_progress;
    handler->handle_close = nullptr;
    handler->handle_general = mdb_handle_general;
}

WT_EVENT_HANDLER* WiredTigerEventHandler::getWtEventHandler() {
    WT_EVENT_HANDLER* ret = static_cast<WT_EVENT_HANDLER*>(this);
    invariant((void*)this == (void*)ret);

    return ret;
}

WiredTigerUtil::ErrorAccumulator::ErrorAccumulator(StringSet* errors)
    : WT_EVENT_HANDLER(defaultEventHandlers()),
      _errors(errors),
      _defaultErrorHandler(handle_error) {
    if (errors) {
        handle_error = onError;
    }
}

// static
int WiredTigerUtil::ErrorAccumulator::onError(WT_EVENT_HANDLER* handler,
                                              WT_SESSION* session,
                                              int error,
                                              const char* message) {
    try {
        ErrorAccumulator* self = static_cast<ErrorAccumulator*>(handler);
        self->_errors->insert(message);
        return self->_defaultErrorHandler(handler, session, error, message);
    } catch (...) {
        std::terminate();
    }
}

int WiredTigerUtil::verifyTable(WiredTigerSession& session,
                                const std::string& uri,
                                const boost::optional<std::string>& configurationOverride,
                                StringSet* errors) {
    ErrorAccumulator eventHandler(errors);

    // Try to close as much as possible to avoid EBUSY errors.
    session.closeAllCursors(uri);
    WiredTigerConnection& connection = session.getConnection();

    // Open a new session with custom error handlers.
    const char* sessionConfig = connection.isEphemeral() ? nullptr : "prefetch=(enabled=true)";
    WiredTigerSession verifySession(&connection, &eventHandler, sessionConfig);

    const char* verifyConfig =
        configurationOverride.has_value() ? configurationOverride->c_str() : nullptr;
    return verifySession.verify(uri.c_str(), verifyConfig);
}

void WiredTigerUtil::validateTableLogging(WiredTigerSession& session,
                                          std::string_view uri,
                                          bool isLogged,
                                          boost::optional<std::string_view> indexName,
                                          ValidateResultsIf& validationResult) {
    if (gWiredTigerSkipTableLoggingChecksDuringValidation) {
        LOGV2(9264500,
              "Skipping validation of table log settings due to usage of "
              "'wiredTigerSkipTableLoggingChecksDuringValidation'",
              "ident"_attr = uri);
        return;
    }

    logv2::DynamicAttributes attrs;
    if (indexName) {
        attrs.add("index", indexName);
    }
    attrs.add("uri", uri);

    auto metadata = WiredTigerUtil::getSourceMetadata(session, uri);
    if (!metadata.isOK()) {
        attrs.add("error", metadata.getStatus());
        LOGV2_WARNING(6898100, "Failed to check WT table logging setting", attrs);

        validationResult.addWarning(fmt::format(
            "Failed to check WT table logging setting for {}",
            indexName ? fmt::format("index '{}'", std::string{*indexName}) : "collection"));

        return;
    }

    WiredTigerConfigParser metadataParser(metadata.getValue());
    auto currentSetting = metadataParser.isTableLoggingEnabled();
    if (!currentSetting || *currentSetting != isLogged) {
        attrs.add("expected", isLogged);
        LOGV2_ERROR(6898101, "Detected incorrect WT table logging setting", attrs);

        validationResult.addError(fmt::format(
            "Detected incorrect table logging setting for {}",
            indexName ? fmt::format("index '{}'", std::string{*indexName}) : "collection"));
    }
}

bool WiredTigerUtil::useTableLogging(const rss::PersistenceProvider& provider,
                                     const NamespaceString& nss,
                                     bool isReplSet,
                                     bool shouldRecoverFromOplogAsStandalone) {
    if (storageGlobalParams.forceDisableTableLogging) {
        invariant(TestingProctor::instance().isEnabled());
        LOGV2(6825405, "Table logging disabled", logAttrs(nss));
        return false;
    }

    // We only turn off logging in the case of:
    // 1) Replication is enabled (the typical deployment), or
    // 2) This is a disaggregated storage mongod, or
    // 3) We're running as a standalone with recoverFromOplogAsStandalone=true
    if (!provider.supportsTableLogging()) {
        return false;
    }

    const bool journalWritesBecauseStandalone = !isReplSet && !shouldRecoverFromOplogAsStandalone;
    if (journalWritesBecauseStandalone) {
        return true;
    }

    // Don't make assumptions if there is no namespace string.
    invariant(nss.size() > 0);

    // Of the replica set configurations:
    if (!nss.isLocalDB()) {
        // All replicated collections are not logged.
        return false;
    }

    if (nss.coll() == "replset.minvalid") {
        // Of local collections, this is derived from the state of the data and therefore
        // not logged.
        return false;
    }

    if (nss == NamespaceString::kDefaultRecordIdsGroupIdNamespace) {
        // The Replicated RecordIds group membership marker is per-node state derived from the
        // replicated oplog stream. It must be reverted by rollback-to-stable together with the
        // data, so it is not logged. Note this also holds when recovering from the oplog as
        // standalone (e.g. at the end of file-copy based initial sync), where
        // 'journalWritesBecauseStandalone' above is false.
        return false;
    }

    // The remainder of local gets logged. In particular, the oplog and user created
    // collections.
    return true;
}

Status WiredTigerUtil::setTableLogging(WiredTigerSession& session,
                                       const std::string& uri,
                                       bool on) {
    if (gWiredTigerSkipTableLoggingChecksOnStartup) {
        LOGV2_DEBUG(5548302, 1, "Skipping table logging check", "uri"_attr = uri);
        return Status::OK();
    }

    const std::string setting = on ? "log=(enabled=true)" : "log=(enabled=false)";

    // Try to close as much as possible to avoid EBUSY errors.
    session.closeAllCursors(uri);
    WiredTigerConnection& connection = session.getConnection();

    // This method uses the WiredTiger config parser to see if the table is in the expected logging
    // state. Only attempt to alter the table when a change is needed. This avoids grabbing heavy
    // locks in WT when creating new tables for collections and indexes. Those tables are created
    // with the proper settings and consequently should not be getting changed here.
    //
    // If the settings need to be changed (only expected at startup), the alter table call must
    // succeed.
    std::string existingMetadata;
    {
        auto managedSession = connection.getUninterruptibleSession();
        auto metadata = getSourceMetadata(*managedSession, uri);
        if (!metadata.isOK()) {
            return metadata.getStatus();
        }
        existingMetadata = std::move(metadata.getValue());
    }

    {
        WiredTigerConfigParser existingMetadataParser(existingMetadata);
        auto currentSetting = existingMetadataParser.isTableLoggingEnabled();
        if (currentSetting && *currentSetting == on) {
            // The table is running with the expected logging settings.
            return Status::OK();
        }
    }

    LOGV2_DEBUG(
        22432, 1, "Changing table logging settings", "uri"_attr = uri, "loggingEnabled"_attr = on);
    // Only alter the metadata once we're sure that we need to change the table settings, since
    // WT_SESSION::alter may return EBUSY and require taking a checkpoint to make progress.
    auto status = connection.getKVEngine()->alterMetadata(uri, setting);
    if (!status.isOK()) {
        // Dump the storage engine's internal state to assist in diagnosis.
        connection.getKVEngine()->dump();

        LOGV2_FATAL(50756,
                    "Failed to update log setting",
                    "uri"_attr = uri,
                    "loggingEnabled"_attr = on,
                    "error"_attr = status.code(),
                    "metadata"_attr = redact(existingMetadata),
                    "message"_attr = status.reason());
    }

    return Status::OK();
}

static int mdb_handle_error_for_statistics(WT_EVENT_HANDLER* handler,
                                           WT_SESSION* session,
                                           int errorCode,
                                           const char* message) {
    if (errorCode == EINVAL) {
        // suppressing error "cannot open a non-statistics cursor before connection is opened" error
        try {
            // Parse the WT JSON message string.
            if (BSONObj obj = fromjson(message); obj.getStringField("msg").ends_with(
                    "cannot open a non-statistics cursor before connection is opened")) {
                return 0;
            }
        } catch (...) {
            // Fall back to default behaviour.
        }
    }
    // If it is not the error above we delegate to the normal error handling.
    return mdb_handle_error(handler, session, errorCode, message);
}

std::unique_ptr<WiredTigerSession> WiredTigerUtil::getStatisticsSession(
    WiredTigerKVEngineBase& engine,
    StatsCollectionPermit& permit,
    WiredTigerEventHandler& eventHandler) {
    // Silence some errors when trying to get statistics during startup
    auto handler = eventHandler.getWtEventHandler();
    handler->handle_error = mdb_handle_error_for_statistics;

    // Obtain a session that can be used during shut down, potentially before the storage engine
    // itself shuts down.
    auto session = std::make_unique<WiredTigerSession>(&engine.getConnection(), handler, permit);
    // Configure the session to avoid being coopted into cache eviction. We never want to block stat
    // fetching on workload issues.
    session->modifyConfiguration("ignore_cache_size=true", "ignore_cache_size=false");
    return session;
}

bool WiredTigerUtil::collectConnectionStatistics(WiredTigerKVEngineBase& engine,
                                                 BSONObjBuilder& bob,
                                                 const std::vector<std::string>& fieldsToInclude) {
    auto* registry = engine.getOTelMetrics();
    boost::optional<StatsCollectionPermit> permit = engine.tryGetStatsCollectionPermit();
    if (!permit) {
        if (registry) {
            registry->recordEngineNotReadyError();
        }
        return false;
    }

    WiredTigerEventHandler eventHandler;
    auto session = getStatisticsSession(engine, *permit, eventHandler);

    // Filter out irrelevant statistic fields.
    std::vector<std::string> categoriesToIgnore = {"LSM"};

    std::stringstream ss;
    ss << "statistics=(" << wiredTigerGlobalOptions.statisticsSetting << ")";
    Status status = WiredTigerUtil::exportStatsBSONAndOTel(
        *session,
        "statistics:",
        ss.str(),
        bob,
        registry,
        fieldsToInclude.empty() ? categoriesToIgnore : fieldsToInclude,
        fieldsToInclude.empty() ? FilterBehavior::kExcludeCategories
                                : FilterBehavior::kIncludeStats);
    if (!status.isOK()) {
        if (registry) {
            registry->recordCollectError();
        }
        bob.append("error", "unable to retrieve statistics");
        bob.append("code", static_cast<int>(status.code()));
        bob.append("reason", status.reason());
    }
    return true;
}

bool WiredTigerUtil::historyStoreStatistics(WiredTigerKVEngine& engine, BSONObjBuilder& bob) {
    // History Storage does not exists on the in Memory storage.
    if (engine.isEphemeral()) {
        return false;
    }

    boost::optional<StatsCollectionPermit> permit = engine.tryGetStatsCollectionPermit();
    if (!permit) {
        return false;
    }

    WiredTigerEventHandler eventHandler;
    auto session = getStatisticsSession(engine, *permit, eventHandler);

    const auto historyStorageStatUri = "statistics:file:WiredTigerHS.wt";

    std::stringstream ss;
    ss << "statistics=(" << wiredTigerGlobalOptions.statisticsSetting << ")";
    Status status = WiredTigerUtil::exportStatsBSONAndOTel(
        *session, historyStorageStatUri, ss.str(), bob, nullptr);
    if (!status.isOK()) {
        bob.append("error", "unable to retrieve statistics");
        bob.append("code", static_cast<int>(status.code()));
        bob.append("reason", status.reason());
    }
    return true;
}

Status WiredTigerUtil::exportStatsBSONAndOTel(WiredTigerSession& session,
                                              const std::string& uri,
                                              const std::string& config,
                                              BSONObjBuilder& bob,
                                              WiredTigerMetrics* registry) {
    return exportStatsBSONAndOTel(
        session, uri, config, bob, registry, {}, FilterBehavior::kExcludeCategories);
}

namespace {
constexpr std::array kOTelStatTypes{WiredTigerUtil::OTelStatType::kNone,
                                    WiredTigerUtil::OTelStatType::kCounter,
                                    WiredTigerUtil::OTelStatType::kGauge};

constexpr const char* toCursorConfig(WiredTigerUtil::OTelStatType t) {
    switch (t) {
        case WiredTigerUtil::OTelStatType::kNone:
            return "otel_none";
        case WiredTigerUtil::OTelStatType::kCounter:
            return "otel_counters";
        case WiredTigerUtil::OTelStatType::kGauge:
            return "otel_gauges";
    }
    MONGO_UNREACHABLE;
}

// The visitors below forward each stat to the OTel registry. A null registry means nothing is
// listening for OTel updates (e.g. BSON-only callers), so they do nothing.
WiredTigerUtil::StatVisitor ignore() {
    return [](std::string_view, long long) {
    };
}

WiredTigerUtil::StatVisitor setCounter(WiredTigerMetrics* registry) {
    return [registry](std::string_view desc, long long v) {
        if (registry) {
            registry->updateCounter(desc, v);
        }
    };
}

WiredTigerUtil::StatVisitor setGauge(WiredTigerMetrics* registry) {
    return [registry](std::string_view desc, long long v) {
        if (registry) {
            registry->updateGauge(desc, v);
        }
    };
}

void appendCursorToBSONAndOTel(WT_CURSOR* cursor,
                               BSONObjBuilder& bob,
                               std::map<string, BSONObjBuilder>& measurementsMappedByCategory,
                               const std::vector<std::string>& filter,
                               WiredTigerUtil::FilterBehavior filterBehavior,
                               const WiredTigerUtil::StatVisitor& onStat) {
    const char* statisticDescription;
    uint64_t statisticValue;
    while (cursor->next(cursor) == 0 &&
           cursor->get_value(cursor, &statisticDescription, nullptr, &statisticValue) == 0) {
        // The description returned by the statistics cursor of the format: "Category: Measurement",
        // like "cache: bytes read into cache" or "cache: bytes written from cache".
        std::string_view key(statisticDescription);
        std::string_view category;
        std::string_view measurement;

        // Attempt to split the description into the category and measurement if a category is
        // provided. Otherwise, attempt to use the first word of the description as the category.
        size_t idx = key.find_first_of(": ");
        if (idx != string::npos) {
            category = key.substr(0, idx);
            measurement = key.substr(idx + 1);
        } else {
            category = key;
            measurement = "num";
        }

        long long value = WiredTigerUtil::castStatisticsValue<long long>(statisticValue);

        switch (filterBehavior) {
            case WiredTigerUtil::FilterBehavior::kExcludeCategories: {
                if (category.size() == 0) {
                    onStat(statisticDescription, value);
                    bob.appendNumber(statisticDescription, value);
                    break;
                }

                bool shouldSkipField =
                    std::find(filter.begin(), filter.end(), category) != filter.end();
                if (shouldSkipField) {
                    continue;
                }

                onStat(statisticDescription, value);
                measurementsMappedByCategory[std::string{category}].appendNumber(
                    str::ltrim(std::string{measurement}), value);
                break;
            }
            case WiredTigerUtil::FilterBehavior::kIncludeStats: {
                bool shouldIncludeField =
                    std::find(filter.begin(), filter.end(), statisticDescription) != filter.end();
                if (shouldIncludeField) {
                    onStat(statisticDescription, value);
                    measurementsMappedByCategory[std::string{category}].appendNumber(
                        str::ltrim(std::string{measurement}), value);
                }
                break;
            }
        }
    }
}

}  // namespace

WiredTigerUtil::StatVisitor WiredTigerUtil::visitorFor(WiredTigerUtil::OTelStatType t,
                                                       WiredTigerMetrics* registry) {
    switch (t) {
        case WiredTigerUtil::OTelStatType::kNone:
            return ignore();
        case WiredTigerUtil::OTelStatType::kCounter:
            return setCounter(registry);
        case WiredTigerUtil::OTelStatType::kGauge:
            return setGauge(registry);
    }
    MONGO_UNREACHABLE;
}

/*
 * Given some existing WT_CURSOR::open config, add otelType to the `statistics=()`
 * subconfig (creating that subconfig if it doesn't already exist).
 */
std::string WiredTigerUtil::extendCursorTypeConfig(std::string_view existing,
                                                   std::string_view otelType) {
    WT_CONFIG_ITEM value;
    int ret = WiredTigerConfigParser(existing).get("statistics", &value);
    if (ret == WT_NOTFOUND) {
        return fmt::format("{},statistics=({})", existing, otelType);
    }
    invariantWTOK(ret, nullptr);

    // value.str points into `existing`, so edit it in-place
    size_t start = value.str - existing.data();
    std::string result(existing);
    if (value.type == WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRUCT) {
        // We already have a list, e.g. "statistics=(foo, bar)". Lists come back from the parser
        // with brackets, e.g. "(fast)". Insert before the closing one.
        result.insert(start + value.len - 1, fmt::format(",{}", otelType));
    } else {
        // A single value, e.g. "statistics=fast". Turn it into a list.
        result.replace(start,
                       value.len,
                       fmt::format("({},{})", std::string_view(value.str, value.len), otelType));
    }
    return result;
}

Status WiredTigerUtil::exportStatsBSONAndOTel(WiredTigerSession& session,
                                              const std::string& uri,
                                              const std::string& config,
                                              BSONObjBuilder& bob,
                                              WiredTigerMetrics* registry,
                                              const std::vector<std::string>& filter,
                                              FilterBehavior filterBehavior) {
    std::vector<std::pair<WiredTigerUtil::OTelStatType, WT_CURSOR*>> cursors;
    ON_BLOCK_EXIT([&] {
        for (auto& [type, cursor] : cursors) {
            cursor->close(cursor);
        }
    });
    for (auto type : kOTelStatTypes) {
        WT_CURSOR* cursor = nullptr;
        std::string typeConfig = toCursorConfig(type);
        std::string cursorConfig = WiredTigerUtil::extendCursorTypeConfig(config, typeConfig);

        // Attempt to open a statistics cursor on the provided URI.
        int ret = session.open_cursor(uri.c_str(), nullptr, cursorConfig.c_str(), &cursor);
        if (ret != 0) {
            return Status(ErrorCodes::CursorNotFound,
                          str::stream() << "unable to open cursor at URI " << uri
                                        << ". reason: " << wiredtiger_strerror(ret));
        }
        invariant(cursor);
        cursors.emplace_back(type, cursor);
    }
    bob.append("uri", uri);
    bob.append("version", wiredtiger_version(NULL, NULL, NULL));

    // measurementsMappedByCategory is used to organize the table's nested BSON structure as we
    // iterate through the WT table. We keep track of each category's measurements in this format:
    // { "cache":
    //       {"bytes read into cache": 30.000, "bytes written from cache": 20.000, ...},
    //   "category":
    //       {"measurement1": value, "measurement2": value, ...},
    //   ...
    // }
    std::map<string, BSONObjBuilder> measurementsMappedByCategory;
    for (auto& [type, cursor] : cursors) {
        appendCursorToBSONAndOTel(cursor,
                                  bob,
                                  measurementsMappedByCategory,
                                  filter,
                                  filterBehavior,
                                  WiredTigerUtil::visitorFor(type, registry));
    }

    // Attach the table statistics to the BSONObjBuilder provided in the function arguments.
    for (auto it = measurementsMappedByCategory.begin(); it != measurementsMappedByCategory.end();
         ++it) {
        const std::string& category = it->first;
        bob.append(category, it->second.obj());
    }
    return Status::OK();
}

std::string WiredTigerUtil::generateRestoreConfig() {
    std::stringstream ss;
    ss << "backup_restore_target=[";

    const auto dbpath = boost::filesystem::path(storageGlobalParams.dbpath);
    for (const auto& entry : boost::filesystem::recursive_directory_iterator(dbpath)) {
        if (boost::filesystem::is_directory(entry)) {
            continue;
        }

        if (entry.path().extension() != kTableExtension) {
            continue;
        }

        // Skip WiredTiger metadata files with the ".wt" extension.
        const std::string filename = entry.path().filename().string();
        if (filename == "WiredTiger.wt" || filename == "WiredTigerHS.wt") {
            continue;
        }

        boost::filesystem::path relativePath =
            boost::filesystem::relative(entry.path(), dbpath).parent_path();
        relativePath /= entry.path().stem();

        ss << "\"table:" << relativePath.string() << "\",";
    }

    ss << "]";

    return ss.str();
}

bool WiredTigerUtil::willRestoreFromBackup() {
    if (!(storageGlobalParams.restore || storageGlobalParams.magicRestore)) {
        return false;
    }

    const auto dbpath = boost::filesystem::path(storageGlobalParams.dbpath);
    return boost::filesystem::exists(dbpath / kWiredTigerBackupFile);
}

void WiredTigerUtil::appendSnapshotWindowSettings(WiredTigerKVEngine* engine, BSONObjBuilder* bob) {
    invariant(engine);
    invariant(bob);

    const Timestamp& stableTimestamp = engine->getStableTimestamp();
    const Timestamp& oldestTimestamp = engine->getOldestTimestamp();

    const unsigned currentAvailableSnapshotWindow =
        stableTimestamp.getSecs() - oldestTimestamp.getSecs();

    auto totalNumberOfSnapshotTooOldErrors = snapshotTooOldErrorCount.load();

    BSONObjBuilder settings(bob->subobjStart("snapshot-window-settings"));
    settings.append("total number of SnapshotTooOld errors", totalNumberOfSnapshotTooOldErrors);
    settings.append("minimum target snapshot window size in seconds",
                    engine->getMinSnapshotHistoryWindowInSeconds());
    settings.append("current available snapshot window size in seconds",
                    static_cast<int>(currentAvailableSnapshotWindow));
    settings.append("latest majority snapshot timestamp available",
                    stableTimestamp.toStringPretty());
    settings.append("oldest majority snapshot timestamp available",
                    oldestTimestamp.toStringPretty());

    std::map<std::string, Timestamp> pinnedTimestamps = engine->getPinnedTimestampRequests();
    settings.append("pinned timestamp requests", static_cast<int>(pinnedTimestamps.size()));

    Timestamp minPinned = Timestamp::max();
    for (const auto& it : pinnedTimestamps) {
        minPinned = std::min(minPinned, it.second);
    }
    settings.append("min pinned timestamp", minPinned);
}

std::string WiredTigerUtil::generateWTVerboseConfiguration() {
    // Mapping between LOGV2 WiredTiger components and their WiredTiger verbose setting counterpart.
    static const StaticImmortal wtVerboseComponents = std::map<logv2::LogComponent, std::string>{
        {logv2::LogComponent::kWiredTigerBackup, "backup"},
        {logv2::LogComponent::kWiredTigerCheckpoint, "checkpoint"},
        {logv2::LogComponent::kWiredTigerCheckpointCleanup, "checkpoint_cleanup"},
        {logv2::LogComponent::kWiredTigerCompact, "compact"},
        {logv2::LogComponent::kWiredTigerDisaggregatedStorage, "disaggregated_storage"},
        {logv2::LogComponent::kWiredTigerEviction, "eviction"},
        {logv2::LogComponent::kWiredTigerFileOps, "fileops"},
        {logv2::LogComponent::kWiredTigerHS, "history_store"},
        {logv2::LogComponent::kWiredTigerLiveRestore, "live_restore"},
        {logv2::LogComponent::kWiredTigerRecovery, "recovery"},
        {logv2::LogComponent::kWiredTigerRTS, "rts"},
        {logv2::LogComponent::kWiredTigerSalvage, "salvage"},
        {logv2::LogComponent::kWiredTigerTimestamp, "timestamp"},
        {logv2::LogComponent::kWiredTigerTransaction, "transaction"},
        {logv2::LogComponent::kWiredTigerVerify, "verify"},
        {logv2::LogComponent::kWiredTigerWriteLog, "log"},
    };

    str::stream cfg;

    // Define the verbose level for each component.
    cfg << "verbose=[";

    // Enable WiredTiger progress messages.
    cfg << "recovery_progress:1,checkpoint_progress:1,compact_progress:1,live_restore_progress:1";

    // Process each LOGV2 WiredTiger component and set the desired verbosity level.
    for (const auto& [component, componentStr] : *wtVerboseComponents) {
        auto severity =
            logv2::LogManager::global().getGlobalSettings().getMinimumLogSeverity(component);

        cfg << ",";

        int level;
        switch (severity.toInt()) {
            case logv2::LogSeverity::Debug(1).toInt():
                level = WT_VERBOSE_DEBUG_1;
                break;
            case logv2::LogSeverity::Debug(2).toInt():
                level = WT_VERBOSE_DEBUG_2;
                break;
            case logv2::LogSeverity::Debug(3).toInt():
                level = WT_VERBOSE_DEBUG_3;
                break;
            case logv2::LogSeverity::Debug(4).toInt():
                level = WT_VERBOSE_DEBUG_4;
                break;
            case logv2::LogSeverity::Debug(5).toInt():
                level = WT_VERBOSE_DEBUG_5;
                break;
            default:
                level = WT_VERBOSE_INFO;
                break;
        }

        cfg << componentStr << ":" << level;
    }

    cfg << "]";

    return cfg;
}

// static
boost::optional<std::string> WiredTigerUtil::getConfigStringFromStorageOptions(
    const BSONObj& options) {
    if (auto wtElem = options[kWiredTigerEngineName]) {
        BSONObj wtObj = wtElem.Obj();
        if (auto configStringElem = wtObj.getField(kConfigStringField)) {
            return configStringElem.String();
        }
    }

    return boost::none;
}

// static
BSONObj WiredTigerUtil::setConfigStringToStorageOptions(const BSONObj& options,
                                                        const std::string& configString) {
    // Storage options may contain settings for non-WiredTiger storage engines (e.g. inMemory).
    // We should leave these settings intact.
    auto wtElem = options[kWiredTigerEngineName];
    auto wtObj = wtElem ? wtElem.Obj() : BSONObj();
    return options.addFields(
        BSON(kWiredTigerEngineName << wtObj.addFields(BSON(kConfigStringField << configString))));
}

void WiredTigerUtil::removeEncryptionFromConfigString(std::string* configString) {
    encryptionOptsRegex->substitute("", configString, pcre::SUBSTITUTE_GLOBAL);
}

// static
BSONObj WiredTigerUtil::getSanitizedStorageOptionsForSecondaryReplication(const BSONObj& options) {
    auto configString = getConfigStringFromStorageOptions(options);
    if (!configString) {
        return options;
    }

    removeEncryptionFromConfigString(configString.get_ptr());
    return setConfigStringToStorageOptions(options, *configString);
}

Status WiredTigerUtil::canRunAutoCompact(bool isEphemeral) {
    if (!gFeatureFlagAutoCompact.isEnabled()) {
        return Status(ErrorCodes::IllegalOperation,
                      "autoCompact() requires its feature flag to be enabled");
    }
    if (isEphemeral) {
        return Status(ErrorCodes::IllegalOperation,
                      "autoCompact() cannot be executed for in-memory configurations");
    }
    if (storageGlobalParams.syncdelay.load() == 0) {
        return Status(ErrorCodes::IllegalOperation,
                      "autoCompact() can only be executed when checkpoints are enabled");
    }
    return Status::OK();
}

// static
uint64_t WiredTigerUtil::genTableId() {
    static Atomic<unsigned long long> nextTableId(WiredTigerUtil::kLastTableId);
    return nextTableId.fetchAndAdd(1);
}

boost::optional<bool> WiredTigerConfigParser::isTableLoggingEnabled() const {
    WT_CONFIG_ITEM value;
    if (auto retCode = get(kLogKeyName, &value); retCode != 0) {
        invariant(
            retCode == WT_NOTFOUND,
            fmt::format("expected WT_NOTFOUND from WT_CONFIG_PARSER::get() but got {} instead",
                        retCode));
        return boost::none;
    }

    if (value.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_STRUCT) {
        return boost::none;
    }

    WiredTigerConfigParser logSettingParser(value);
    WT_CONFIG_ITEM enabledValue;
    // Not taking into consideration multiple "enabled" sub-keys within the "log" struct.
    if (auto retCode = logSettingParser.get(kLogEnabledKeyName, &enabledValue); retCode != 0) {
        invariant(retCode == WT_NOTFOUND,
                  fmt::format("expected WT_NOTFOUND from WT_CONFIG_PARSER::get() but got {} "
                              "instead. Log key value: {}",
                              retCode,
                              std::string_view{value.str, value.len}));
        return boost::none;
    }

    if (enabledValue.type != WT_CONFIG_ITEM::WT_CONFIG_ITEM_BOOL) {
        return boost::none;
    }

    return enabledValue.val;
}

int WiredTigerUtil::handleWtEvictionEvent(WT_SESSION* session) {
    if (!session->app_private) {
        return 0;
    }
    auto opCtx = reinterpret_cast<OperationContext*>(session->app_private);

    if (!opCtx->checkForInterruptNoAssert().isOK()) {
        auto& metrics = StorageExecutionContext::get(opCtx)->getStorageMetrics();
        // Check killTime as it can be 0 for a short window when interrupted during shutdown.
        auto killTime = opCtx->getKillTime();
        if (!metrics.interruptResponseNs.load() && killTime) {
            auto ts = opCtx->getServiceContext()->getTickSource();
            auto duration =
                durationCount<Nanoseconds>(ts->ticksTo<Nanoseconds>(ts->getTicks() - killTime));
            metrics.incrementInterruptResponseNs(duration);
        }
        cancelledCacheMetric.increment();
        return -1;
    }

    return 0;
}

long long WiredTigerUtil::getCancelledCacheMetric_forTest() {
    return cancelledCacheMetric.get();
}

void WiredTigerUtil::logMetadata(WiredTigerSession& session, std::string_view uri) {
    WT_CURSOR* cursor = _getMaybeCachedCursor(session, "metadata:", kMetadataTableId);
    ScopeGuard releaser = [&] {
        session.releaseCursor(kMetadataTableId, cursor, "");
    };

    const char* key = nullptr;
    const char* value = nullptr;
    while ((cursor->next(cursor) == 0) && (cursor->get_key(cursor, &key) == 0) &&
           (cursor->get_value(cursor, &value) == 0)) {
        LOGV2_INFO(
            11504300, "Contents of WT metadata table.", "key"_attr = key, "value"_attr = value);
    }
}

void WiredTigerUtil::truncate(WiredTigerRecoveryUnit& ru, const std::string& uri) {
    invariantWTOK(WT_OP_CHECK(ru.getSession()->truncate(uri.c_str(), nullptr, nullptr, nullptr)),
                  *ru.getSession());
}

Status WiredTigerUtil::createTable(WiredTigerRecoveryUnit& ru,
                                   const char* uri,
                                   const char* config) {
    uassert(ErrorCodes::IllegalOperation,
            "Cannot create a table while in read-only mode",
            !ru.readOnly());

    invariant(ru.inUnitOfWork());
    auto* kvEngine = ru.getConnection()->getKVEngine();
    auto& session = *ru.getSessionNoTxn();
    LOGV2(51780, "create table", "uri"_attr = uri, "config"_attr = config);

    const bool publishCreate = kvEngine && kvEngine->usesSchemaEpochs();
    std::unique_lock<std::mutex> lock;
    bool inStepdown = false;
    if (publishCreate) {
        lock = kvEngine->lockStepDown();
        inStepdown = !kvEngine->getStepDownTimestamp().isNull();
    }

    const auto status = wtRCToStatus(session.create(uri, config), session);
    if (status.isOK()) {
        using StepdownState = WiredTigerRecoveryUnit::StepdownState;
        auto state = inStepdown ? StepdownState::after : StepdownState::before;
        ru.onCreateTable(uri, state);
    }

    return status;
}

namespace {
// Extract bits <start> to <end> from a value (counting from LSB == 0).
constexpr uint64_t getBits(uint64_t x, int start, int end) {
    return (x & ((1U << start) - 1U)) >> end;
}

// See intpack_inline.h in WiredTiger for documentation of this format. Note that despite using
// int64_t these do not support negative numbers as RecordIds are always greater than zero.
constexpr uint8_t k1ByteMarker = 0b10000000;
constexpr uint8_t k2ByteMarker = 0b11000000;
constexpr uint8_t kMultiByteMarker = 0b11100000;

constexpr int64_t k1ByteMax = (1 << 6) - 1;
constexpr int64_t k2ByteMax = (1 << 13) + k1ByteMax;
}  // namespace

int64_t WiredTigerUtil::decodePackedRecordId(std::span<const char> buf) {
    massert(ErrorCodes::BadValue, "buffer too short for record id", buf.size() > 0);
    auto p = reinterpret_cast<const uint8_t*>(buf.data());

    // One-byte format: 10 followed by a 6-bit number
    if ((*p & 0b11000000) == k1ByteMarker) {
        return getBits(*p, 6, 0);
    }

    // Two-byte format: 110 followed by a 13-bit number. The number is biased so that all-zeroes is
    // one greater than the maximum possible one-byte format.
    if ((*p & 0b11100000) == k2ByteMarker) {
        massert(ErrorCodes::BadValue, "buffer too short for record id", buf.size() >= 2);
        return (getBits(p[0], 5, 0) << 8) + p[1] + k1ByteMax + 1;
    }

    // Multi-byte format: 1110 followed by four size bits. As with the two-byte format, the payload
    // value is biased so that all-zeroes is one greater than the maximum possible two-byte format.
    if ((*p & 0b11110000) == kMultiByteMarker) {
        uint8_t len = *p++ & 0xf;
        massert(ErrorCodes::BadValue, "buffer too short for record id", len < buf.size());
        massert(ErrorCodes::BadValue,
                "encoded value too large for record id",
                len < kMaxPackedRecordIdSize);

        uint64_t x = 0;
        for (; len != 0; --len)
            x = (x << 8) | *p++;
        massert(ErrorCodes::BadValue,
                "encoded value too large for record id",
                x < std::numeric_limits<int64_t>::max() - k2ByteMax);
        return x + k2ByteMax + 1;
    }

    masserted(ErrorCodes::BadValue, "invalid leading byte of record id");
}

size_t WiredTigerUtil::encodePackedRecordId(int64_t rid, std::span<char> buf) {
    massert(ErrorCodes::BadValue, "cannot encode negative record id", rid >= 0);
    massert(ErrorCodes::BadValue, "buffer too short for record id", buf.size() > 0);
    auto p = reinterpret_cast<uint8_t*>(buf.data());

    if (rid <= k1ByteMax) {
        p[0] = k1ByteMarker | static_cast<uint8_t>(rid);
        return 1;
    }

    if (rid <= k2ByteMax) {
        massert(ErrorCodes::BadValue, "buffer too short for record id", buf.size() >= 2);
        uint64_t x = rid - (k1ByteMax + 1);
        p[0] = k2ByteMarker | static_cast<uint8_t>(x >> 8);
        p[1] = static_cast<uint8_t>(x);
        return 2;
    }

    uint64_t x = rid - (k2ByteMax + 1);
    // ((1 << 6) + (1 << 13)) could legally encode as E0, but WiredTiger instead
    // chooses E100 to avoid ever having the encoded length decrease.
    size_t len = x == 0 ? 1 : sizeof(x) - std::countl_zero(x) / 8;
    massert(ErrorCodes::BadValue, "buffer too short for record id", len < buf.size());
    p[0] = kMultiByteMarker | static_cast<uint8_t>(len);
    for (size_t i = len; i != 0; --i)
        p[i] = static_cast<uint8_t>(x >> (8 * (len - i)));
    return len + 1;
}

}  // namespace mongo
