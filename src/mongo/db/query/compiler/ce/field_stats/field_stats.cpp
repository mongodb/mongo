// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"

#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/hex.h"
#include "mongo/util/murmur3.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <array>
#include <utility>

namespace mongo::ce {
namespace {

// Backslash-escapes '|' (the _id separator) and '\' itself, so that field paths containing
// either character cannot collide with another path list in the _id string.
std::string escapeFieldPath(const std::string& path) {
    std::string escaped;
    escaped.reserve(path.size());
    for (const char c : path) {
        if (c == '\\' || c == '|') {
            escaped.push_back('\\');
        }
        escaped.push_back(c);
    }
    return escaped;
}

}  // namespace

std::string hashFieldStatsCollation(const CollatorInterface* collator) {
    const auto bson = collator ? collator->getSpec().toBSON() : CollationSpec::kSimpleSpec;
    std::array<char, 16> hash;
    murmur3(bson.asDataRange(), /*seed=*/0, hash);
    return hexblob::encodeLower(hash.data(), hash.size());
}

boost::optional<sbe::value::TagValueOwned> makeFieldStatsComparisonKey(
    sbe::value::TagValueView value, const CollatorInterface* collator) {
    if (!collator || !sbe::value::isStringOrSymbol(value.tag)) {
        return boost::none;
    }
    const auto key =
        collator->getComparisonKey(sbe::value::getStringOrSymbolView(value.tag, value.value));
    return sbe::value::TagValueOwned::fromRaw(sbe::value::makeNewString(key.getKeyData()));
}

std::string makeFieldStatsId(const UUID& collectionUuid,
                             std::vector<std::string> fieldPaths,
                             const CollatorInterface* collator) {
    tassert(13175805, "A field-stats id requires at least one field path", !fieldPaths.empty());
    std::sort(fieldPaths.begin(), fieldPaths.end());

    str::stream id;
    id << kFieldStatsSchemaVersion << "|" << collectionUuid.toString();
    for (const auto& path : fieldPaths) {
        id << "|" << escapeFieldPath(path);
    }
    id << "|" << hashFieldStatsCollation(collator);
    return id;
}

void validateFieldStatsPath(std::string_view path) {
    const FieldRef fieldRef(path);
    uassert(6799703, "Key path is empty", !fieldRef.empty());

    const auto numericPathComponents = fieldRef.getNumericPathComponents(0);
    uassert(6799704,
            str::stream() << "Key path contains numeric component "
                          << fieldRef.getPart(*(numericPathComponents.begin())),
            numericPathComponents.empty());

    for (size_t i = 0; i < fieldRef.numParts(); ++i) {
        uassertStatusOK(FieldPath::validateFieldName(fieldRef.getPart(i)));
    }
}

Status SingleFieldStats::validate() const {
    if (ndv < 0.0) {
        return {ErrorCodes::BadValue, str::stream() << "ndv (" << ndv << ") must not be negative"};
    }
    const double countedDocs = static_cast<double>(nonScalarDocsNum) +
        static_cast<double>(nullDocsNum) + static_cast<double>(missingDocsNum) +
        static_cast<double>(undefinedDocsNum) + static_cast<double>(headDocsNum);
    if (countedDocs > static_cast<double>(totalDocsNum)) {
        return {ErrorCodes::BadValue,
                str::stream() << "nonScalarDocsNum + nullDocsNum + missingDocsNum + "
                                 "undefinedDocsNum + headDocsNum ("
                              << countedDocs << ") must not exceed totalDocsNum (" << totalDocsNum
                              << ")"};
    }
    return Status::OK();
}

double SingleFieldStats::residualDocsNum() const {
    return std::max(0.0,
                    static_cast<double>(totalDocsNum) -
                        (static_cast<double>(nonScalarDocsNum) + static_cast<double>(nullDocsNum) +
                         static_cast<double>(missingDocsNum) +
                         static_cast<double>(undefinedDocsNum) + static_cast<double>(headDocsNum)));
}

double SingleFieldStats::residualNdv() const {
    return std::max(0.0,
                    ndv - static_cast<double>(mcv.size()) - (nullDocsNum > 0 ? 1.0 : 0.0) -
                        (missingDocsNum > 0 || undefinedDocsNum > 0 ? 1.0 : 0.0));
}

Status CompoundFieldStats::validate() const {
    if (ndvs.size() < 4 || ndvs.size() > kMaxFieldStatsFields + 2) {
        return {ErrorCodes::BadValue,
                str::stream() << "Compound field statistics need n + 2 NDVs for 2 <= n <= "
                              << kMaxFieldStatsFields << ", found " << ndvs.size()};
    }
    for (size_t i = 0; i < ndvs.size(); ++i) {
        if (ndvs[i] < 0.0) {
            return {ErrorCodes::BadValue,
                    str::stream() << "ndv[" << i << "] (" << ndvs[i] << ") must not be negative"};
        }
    }
    return Status::OK();
}

void CompoundFieldStats::capNdvs() {
    for (auto& ndv : ndvs) {
        ndv = std::min(ndv, static_cast<double>(totalDocsNum));
    }
}

namespace {

// Returns the document count recorded for the SBE type named after 'tag' in 'basic'.
std::int64_t typeCountOf(const BasicStatistics& basic, sbe::value::TypeTags tag) {
    const auto name = stats::serialize(tag);
    for (const auto& frequency : basic.getTypeCount()) {
        if (frequency.getTypeName() == name) {
            return frequency.getCount();
        }
    }
    return 0;
}

}  // namespace

StatusWith<SingleFieldStats> makeSingleFieldStatsFromDoc(const SingleFieldStatsDoc& doc,
                                                         const CollatorInterface* collator) {
    const auto& basic = doc.getBasicStatistics();
    const auto& ndvSketch = doc.getNdvSketch();
    if (!ndvSketch) {
        return {ErrorCodes::BadValue, "Single-field statistics need an NDV sketch"};
    }

    SingleFieldStats stats{
        .ndv = static_cast<double>(ndvSketch->getNdv()),
        .nonScalarDocsNum = static_cast<size_t>(basic.getNonScalarCount()),
        .nullDocsNum = static_cast<size_t>(typeCountOf(basic, sbe::value::TypeTags::Null)),
        .missingDocsNum = static_cast<size_t>(basic.getMissingCount()),
        .undefinedDocsNum =
            static_cast<size_t>(typeCountOf(basic, sbe::value::TypeTags::bsonUndefined)),
        .totalDocsNum = static_cast<size_t>(basic.getDocumentCount())};

    // A document without an MCV sketch has no monitored values.
    if (const auto& mcvSketch = doc.getMcvSketch()) {
        const auto& entries = mcvSketch->getEntries();
        stats.mcv.reserve(entries.size());
        for (const auto& entry : entries) {
            const auto estFreq = static_cast<size_t>(entry.getEstFreq());
            const auto err = static_cast<size_t>(entry.getErr());
            if (err > estFreq) {
                return {ErrorCodes::BadValue, "An MCV entry's err must not exceed its estFreq"};
            }
            if (estFreq > stats.totalDocsNum) {
                return {ErrorCodes::BadValue,
                        "An MCV entry's estFreq must not exceed totalDocsNum"};
            }
            auto value = sbe::bson::convertToOwned(entry.getValue().getElement());
            if (auto key = makeFieldStatsComparisonKey(value.view(), collator)) {
                value = std::move(*key);
            }
            const bool inserted =
                stats.mcv
                    .emplace(stats::SBEValue(value.releaseToRaw()), McvEntryStats{estFreq, err})
                    .second;
            if (!inserted) {
                return {ErrorCodes::BadValue, "The MCV list must not contain duplicate values"};
            }
            stats.headDocsNum += estFreq - err;
            if (stats.headDocsNum > stats.totalDocsNum) {
                return {ErrorCodes::BadValue,
                        "The sum of the MCV entries' lower bounds must not exceed totalDocsNum"};
            }
        }
    }

    // 'ndv' is an HLL estimate and may exceed the number of documents.
    stats.ndv = std::min(stats.ndv, static_cast<double>(stats.totalDocsNum));
    if (auto status = stats.validate(); !status.isOK()) {
        return status;
    }
    return stats;
}

StatusWith<CompoundFieldStats> makeCompoundFieldStatsFromDoc(const CompoundFieldStatsDoc& doc,
                                                             size_t numFields) {
    if (numFields < 2 || numFields > kMaxFieldStatsFields) {
        return {ErrorCodes::BadValue,
                str::stream() << "Compound field statistics cover 2 to " << kMaxFieldStatsFields
                              << " fields, requested " << numFields};
    }
    const auto& ndvSketches = doc.getNdvSketches();
    if (ndvSketches.size() != numFields + 2) {
        return {ErrorCodes::BadValue,
                str::stream() << "Statistics over " << numFields << " fields need " << numFields + 2
                              << " NDV sketches, found " << ndvSketches.size()};
    }

    CompoundFieldStats stats{.totalDocsNum = static_cast<size_t>(doc.getDocumentCount())};
    for (const auto& sketch : ndvSketches) {
        stats.ndvs.push_back(static_cast<double>(sketch.getNdv()));
    }
    stats.capNdvs();
    if (auto status = stats.validate(); !status.isOK()) {
        return status;
    }
    return stats;
}

}  // namespace mongo::ce
