// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_builder.h"

#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/stats/field_values.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo::ce {
namespace {

// Validates the number of paths and each path, and parses them in the order given.
std::vector<FieldPath> parseFieldStatsKeyPaths(const std::vector<std::string>& fieldPaths) {
    uassert(13176201,
            str::stream() << "fieldStats mode supports between 1 and " << kMaxFieldStatsFields
                          << " key paths",
            !fieldPaths.empty() && fieldPaths.size() <= kMaxFieldStatsFields);

    std::vector<FieldPath> parsedPaths;
    parsedPaths.reserve(fieldPaths.size());
    for (const auto& path : fieldPaths) {
        validateFieldStatsPath(path);
        parsedPaths.emplace_back(path);
    }
    return parsedPaths;
}

// Single field statistics are collected per path, so paths are sorted canonically and must be
// distinct, but overlapping paths such as "a" and "a.b" are fine.
std::vector<FieldPath> parseSingleFieldStatsKeyPaths(const std::vector<std::string>& fieldPaths) {
    auto parsedPaths = parseFieldStatsKeyPaths(fieldPaths);
    std::sort(parsedPaths.begin(), parsedPaths.end());
    uassert(14001804,
            "fieldStats mode key paths must be distinct",
            std::adjacent_find(parsedPaths.begin(), parsedPaths.end()) == parsedPaths.end());
    return parsedPaths;
}

// Compound statistics treat the paths as one tuple: they are sorted canonically, must be distinct
// and must not overlap.
std::vector<FieldPath> normalizeFieldStatsKeyPaths(const std::vector<std::string>& fieldPaths) {
    auto parsedPaths = parseFieldStatsKeyPaths(fieldPaths);
    std::sort(parsedPaths.begin(), parsedPaths.end());

    // Compare every pair: "a-b" sorts between "a" and "a.b".
    for (size_t leftIndex = 0; leftIndex < parsedPaths.size(); ++leftIndex) {
        const auto& leftPath = parsedPaths[leftIndex];
        for (size_t rightIndex = leftIndex + 1; rightIndex < parsedPaths.size(); ++rightIndex) {
            const auto& rightPath = parsedPaths[rightIndex];
            uassert(13176202, "fieldStats mode key paths must be distinct", leftPath != rightPath);
            uassert(13176203,
                    str::stream() << "fieldStats mode key paths may not overlap: '"
                                  << leftPath.fullPath() << "' is a prefix of '"
                                  << rightPath.fullPath() << "'",
                    !leftPath.isPrefixOf(rightPath));
        }
    }
    return parsedPaths;
}

// Returns true if the value at 'path' is an empty array, resolving the path without traversing
// arrays (an array along the path is not an empty array at the path).
bool isEmptyArrayAtPath(const BSONObj& document, const FieldPath& path) {
    BSONObj current = document;
    for (size_t i = 0; i < path.getPathLength(); ++i) {
        const auto element = current.getField(path.getFieldName(i));
        if (i + 1 == path.getPathLength()) {
            return element.type() == BSONType::array && element.Obj().isEmpty();
        }
        if (element.type() != BSONType::object) {
            return false;
        }
        current = element.Obj();
    }
    return false;
}

}  // namespace

SingleFieldStatsBuilder::SingleFieldStatsBuilder(const std::vector<std::string>& fieldPaths,
                                                 const UUID& collectionUuid,
                                                 const CollatorInterface* collator)
    : _parsedPaths(parseSingleFieldStatsKeyPaths(fieldPaths)),
      _collectionUuid(collectionUuid),
      _collator(collator) {
    for (size_t i = 0; i < _parsedPaths.size(); ++i) {
        _fields.emplace_back(_collator);
    }
}

void SingleFieldStatsBuilder::accumulate(const BSONObj& document) {
    for (size_t i = 0; i < _parsedPaths.size(); ++i) {
        auto& field = _fields[i];
        ++field.documentCount;
        try {
            // One path at a time: per-field statistics must not see cross products across fields.
            const auto [tuples, hasNonScalar] = stats::extractFieldValues(
                document, std::span<const FieldPath>(&_parsedPaths[i], 1));
            if (hasNonScalar) {
                ++field.nonScalarCount;
                field.emptyArrayCount += isEmptyArrayAtPath(document, _parsedPaths[i]);
                continue;
            }

            // Without arrays, a single path yields exactly one tuple holding one value.
            tassert(14001800,
                    "A single path without arrays must yield exactly one value",
                    tuples.size() == 1 && tuples.front().size() == 1);
            const auto& tuple = tuples.front();
            const auto value = tuple.front();

            if (value.tag == sbe::value::TypeTags::Nothing) {
                ++field.missingCount;
                // Missing is distinct from null for NDV; it is excluded from the MCV.
                field.ndv.accumulate(tuple);
                continue;
            }

            // Booleans and NaNs are also counted in the type counts, as in the histogram builder.
            ++field.typeCounts[value.tag];
            if (value.tag == sbe::value::TypeTags::Boolean) {
                ++(sbe::value::bitcastTo<bool>(value.value) ? field.trueCount : field.falseCount);
            } else if (sbe::value::isNumber(value.tag) &&
                       std::isnan(stats::valueToDouble(value.tag, value.value))) {
                ++field.nanCount;
            }
            field.ndv.accumulate(tuple);
            field.mcv.accumulate(tuple);
        } catch (const ExceptionFor<ErrorCodes::ExceededMemoryLimit>& ex) {
            // Oversized array products are excluded from these statistics anyway.
            ++field.nonScalarCount;
            if (!std::exchange(_loggedMemoryLimitExceeded, true)) {
                LOGV2_WARNING(14001801,
                              "Excluding documents from single field statistics because the "
                              "product of their array values exceeds the memory limit; logged "
                              "once per analyze run",
                              "collectionUUID"_attr = _collectionUuid,
                              "path"_attr = _parsedPaths[i].fullPath(),
                              "error"_attr = ex.toStatus());
            }
        }
    }
}

std::vector<SingleFieldStatsDoc> SingleFieldStatsBuilder::getStats() const {
    std::vector<SingleFieldStatsDoc> docs;
    docs.reserve(_fields.size());
    for (size_t i = 0; i < _fields.size(); ++i) {
        const auto& field = _fields[i];

        std::vector<TypeFrequency> typeCounts;
        typeCounts.reserve(field.typeCounts.size());
        for (const auto& [tag, count] : field.typeCounts) {
            TypeFrequency frequency;
            frequency.setTypeName(stats::serialize(tag));
            frequency.setCount(count);
            typeCounts.push_back(std::move(frequency));
        }

        BasicStatistics basic;
        basic.setDocumentCount(field.documentCount);
        basic.setTrueCount(field.trueCount);
        basic.setFalseCount(field.falseCount);
        basic.setNanCount(field.nanCount);
        basic.setEmptyArrayCount(field.emptyArrayCount);
        basic.setMissingCount(field.missingCount);
        basic.setNonScalarCount(field.nonScalarCount);
        basic.setTypeCount(std::move(typeCounts));

        SingleFieldStatsDoc doc;
        doc.set_id(makeFieldStatsId(_collectionUuid, {_parsedPaths[i].fullPath()}, _collator));
        doc.setSchemaVersion(kFieldStatsSchemaVersion);
        doc.setCollectedAt(_collectedAt);
        doc.setCollation(_collator ? _collator->getSpec() : CollationSpec::kSimpleCollation);
        doc.setBasicStatistics(std::move(basic));
        // A single field persists exactly one NDV sketch and one MCV sketch.
        doc.setNdvSketch(field.ndv.getStats().front());
        doc.setMcvSketch(field.mcv.getStats().front());
        docs.push_back(std::move(doc));
    }
    return docs;
}

CompoundFieldStatsBuilder::CompoundFieldStatsBuilder(const std::vector<std::string>& fieldPaths,
                                                     const UUID& collectionUuid,
                                                     const CollatorInterface* collator)
    : _parsedPaths(normalizeFieldStatsKeyPaths(fieldPaths)),
      _collectionUuid(collectionUuid),
      _collator(collator),
      _ndv(_parsedPaths.size(), _collator) {
    uassert(14001802,
            "Compound field statistics require at least 2 key paths",
            _parsedPaths.size() >= 2);
}

void CompoundFieldStatsBuilder::accumulate(const BSONObj& document) {
    ++_documentCount;
    try {
        const auto [tuples, hasNonScalar] = stats::extractFieldValues(document, _parsedPaths);
        if (hasNonScalar) {
            return;
        }
        for (const auto& tuple : tuples) {
            _ndv.accumulate(tuple);
        }
    } catch (const ExceptionFor<ErrorCodes::ExceededMemoryLimit>& ex) {
        // Oversized array products are excluded from these statistics anyway.
        if (!std::exchange(_loggedMemoryLimitExceeded, true)) {
            LOGV2_WARNING(14001803,
                          "Excluding documents from compound field statistics because the "
                          "product of their array values exceeds the memory limit; logged once "
                          "per analyze run",
                          "collectionUUID"_attr = _collectionUuid,
                          "error"_attr = ex.toStatus());
        }
    }
}

CompoundFieldStatsDoc CompoundFieldStatsBuilder::getStats() const {
    std::vector<std::string> fieldPaths;
    fieldPaths.reserve(_parsedPaths.size());
    for (const auto& path : _parsedPaths) {
        fieldPaths.push_back(path.fullPath());
    }

    CompoundFieldStatsDoc doc;
    doc.set_id(makeFieldStatsId(_collectionUuid, std::move(fieldPaths), _collator));
    doc.setSchemaVersion(kFieldStatsSchemaVersion);
    doc.setCollectedAt(_collectedAt);
    doc.setCollation(_collator ? _collator->getSpec() : CollationSpec::kSimpleCollation);
    doc.setDocumentCount(_documentCount);
    doc.setNdvSketches(_ndv.getStats());
    return doc;
}

HistogramStatistics makeHistogramStatistics(double documents,
                                            double sampleRate,
                                            const stats::CEHistogram& histogram) {
    const BSONObj serialized = histogram.serialize();

    BSONObjBuilder basic;
    basic.append("documentCount", static_cast<long long>(documents));
    for (const auto field : {"trueCount", "falseCount", "nanCount", "emptyArrayCount"}) {
        basic.append(field, serialized[field].safeNumberLong());
    }
    basic.append("missingCount", 0LL);
    basic.append("nonScalarCount", 0LL);
    basic.append(serialized["typeCount"]);

    BSONObjBuilder builder;
    builder.append("sampleRate", sampleRate);
    builder.append("basicStatistics", basic.obj());
    builder.append(serialized["scalarHistogram"]);
    if (auto arrayStats = serialized["arrayStatistics"]) {
        builder.append(arrayStats);
    }
    return HistogramStatistics::parseOwned(builder.obj(), IDLParserContext("HistogramStatistics"));
}

}  // namespace mongo::ce
