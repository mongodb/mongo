// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_builder.h"

#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/stats/field_values.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo::ce {
namespace {

// Single field statistics are collected independently per path, so any number of paths is
// supported, including none. Paths are sorted canonically and must be distinct, but overlapping
// paths such as "a" and "a.b" are fine.
std::vector<FieldPath> normalizeSingleFieldStatsKeyPaths(std::vector<FieldPath> fieldPaths) {
    std::sort(fieldPaths.begin(), fieldPaths.end());
    uassert(14001804,
            "fieldStats mode key paths must be distinct",
            std::adjacent_find(fieldPaths.begin(), fieldPaths.end()) == fieldPaths.end());
    return fieldPaths;
}

// Compound statistics treat the paths as one tuple: they are sorted canonically, must be distinct
// and must not overlap.
std::vector<FieldPath> normalizeCompoundFieldStatsKeyPaths(std::vector<FieldPath> parsedPaths) {
    uassert(13176201,
            str::stream() << "Compound field statistics require between 2 and "
                          << kMaxFieldStatsFields << " key paths",
            parsedPaths.size() >= 2 && parsedPaths.size() <= kMaxFieldStatsFields);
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

}  // namespace

SingleFieldStatsBuilder::SingleFieldStatsBuilder(const std::vector<FieldPath>& requiredFieldPaths,
                                                 const UUID& collectionUuid,
                                                 const CollatorInterface* collator,
                                                 size_t maxMcvCountersPerField,
                                                 size_t maxFieldPaths)
    : _collectionUuid(collectionUuid),
      _collator(collator),
      _maxMcvCountersPerField(maxMcvCountersPerField),
      _remainingAdditionalPaths(maxFieldPaths) {
    for (const auto& path : normalizeSingleFieldStatsKeyPaths(requiredFieldPaths)) {
        auto* node = _root.get();
        for (size_t i = 0; i < path.getPathLength(); ++i) {
            const auto name = path.getFieldName(i);
            auto* child = node->findChild(name);
            if (!child) {
                child = node->emplace_back(std::string{name});
                child->value = std::make_unique<PathState>();
                if (_remainingAdditionalPaths > 0) {
                    --_remainingAdditionalPaths;
                }
            }
            node = child;
        }
        node->value->field = std::make_unique<FieldState>(_collator, _maxMcvCountersPerField);
    }
}

void SingleFieldStatsBuilder::FieldState::observe(const BSONElement& element) {
    if (element.isABSONObj()) {
        ++nonScalarCount;
        emptyArrayCount += element.type() == BSONType::array && element.Obj().isEmpty();
        return;
    }

    const auto value = sbe::bson::convertToView(element);
    // Booleans and NaNs are also counted in the type counts, as in the histogram builder.
    ++typeCounts[value.tag];
    if (value.tag == sbe::value::TypeTags::Boolean) {
        ++(sbe::value::bitcastTo<bool>(value.value) ? trueCount : falseCount);
    } else if (sbe::value::isNaN(value.tag, value.value)) {
        ++nanCount;
    }
    const std::array tuple{value};
    ndv.accumulate(tuple);
    mcv.accumulate(tuple);
}

void SingleFieldStatsBuilder::accumulate(const BSONObj& document) {
    ++_documentCount;
    observeObject(*_root, document);
}

SingleFieldStatsBuilder::PathNode* SingleFieldStatsBuilder::discoverChild(
    PathNode& parent, const BSONElement& element) {
    const auto name = element.fieldNameStringData();
    if (FieldRef::isNumericPathComponentStrict(name) ||
        !FieldPath::validateFieldName(name).isOK()) {
        return nullptr;
    }
    auto* node = parent.emplace_back(std::string{name});
    if (element.type() != BSONType::array) {
        node->value = std::make_unique<PathState>();
    }
    return node;
}

void SingleFieldStatsBuilder::observeObject(PathNode& parent, const BSONObj& object) {
    if (_remainingAdditionalPaths == 0 && parent.isLeaf()) {
        return;
    }
    for (const auto& element : object) {
        auto* node = parent.findChild(element.fieldNameStringData());
        const bool isNewPath = !node;
        if (isNewPath && _remainingAdditionalPaths > 0) {
            node = discoverChild(parent, element);
        }
        if (!node || !node->value) {
            continue;
        }
        auto& state = *node->value;
        // A field name may repeat in an object; observe only the first occurrence, like
        // BSONObj::getField(), so that each path counts once per document.
        if (state.lastSeenDocument == _documentCount) {
            continue;
        }
        state.lastSeenDocument = _documentCount;

        if (!state.field && _remainingAdditionalPaths > 0) {
            state.field = std::make_unique<FieldState>(_collator, _maxMcvCountersPerField);
            // Existing prefixes already counted toward the budget during construction.
            if (isNewPath) {
                --_remainingAdditionalPaths;
            }
        }
        if (state.field) {
            state.field->observe(element);
        }
        switch (element.type()) {
            case BSONType::object:
                observeObject(*node, element.Obj());
                break;
            case BSONType::array:
                // Never traversed: the paths below count it as non-scalar instead.
                ++state.arrayCount;
                break;
            default:
                break;
        }
    }
}

SingleFieldStatsDoc SingleFieldStatsBuilder::makeStatsDoc(std::string path,
                                                          const FieldState& field,
                                                          std::int64_t arraysAlongPathCount) const {
    const auto nonScalarCount = arraysAlongPathCount + field.nonScalarCount;
    auto missingCount = _documentCount - nonScalarCount;
    std::vector<TypeFrequency> typeCounts;
    typeCounts.reserve(field.typeCounts.size());
    for (const auto& [tag, count] : field.typeCounts) {
        missingCount -= count;
        TypeFrequency frequency;
        frequency.setTypeName(stats::serialize(tag));
        frequency.setCount(count);
        typeCounts.push_back(std::move(frequency));
    }

    BasicStatistics basic;
    basic.setDocumentCount(_documentCount);
    basic.setTrueCount(field.trueCount);
    basic.setFalseCount(field.falseCount);
    basic.setNanCount(field.nanCount);
    basic.setEmptyArrayCount(field.emptyArrayCount);
    basic.setMissingCount(missingCount);
    basic.setNonScalarCount(nonScalarCount);
    basic.setTypeCount(std::move(typeCounts));

    SingleFieldStatsDoc doc;
    doc.set_id(makeFieldStatsId(_collectionUuid, {std::move(path)}, _collator));
    doc.setSchemaVersion(kFieldStatsSchemaVersion);
    doc.setCollectedAt(_collectedAt);
    doc.setCollation(_collator ? _collator->getSpec() : CollationSpec::kSimpleCollation);
    doc.setBasicStatistics(std::move(basic));
    // A missing path has no BSON element to visit, but it contributes one distinct value.
    if (missingCount > 0) {
        auto ndvWithMissing = field.ndv;
        ndvWithMissing.accumulate(std::array{sbe::value::TagValueView::nothing()});
        doc.setNdvSketch(ndvWithMissing.getStats().front());
    } else {
        doc.setNdvSketch(field.ndv.getStats().front());
    }
    doc.setMcvSketch(field.mcv.getStats().front());
    return doc;
}

std::vector<SingleFieldStatsDoc> SingleFieldStatsBuilder::getStats() const {
    std::vector<SingleFieldStatsDoc> docs;
    std::int64_t arraysAlongPath = 0;
    visitPathTreeNodes(
        _root.get(),
        [&](const PathNode* node, const std::string& path) {
            // Tombstones have no fields and no descendants to count arrays for.
            if (!node->value) {
                return;
            }
            const auto& state = *node->value;
            if (state.field) {
                docs.push_back(makeStatsDoc(path, *state.field, arraysAlongPath));
            }
            arraysAlongPath += state.arrayCount;
        },
        [&](const PathNode* node) {
            if (!node->value) {
                return;
            }
            const auto& state = *node->value;
            arraysAlongPath -= state.arrayCount;
        });
    return docs;
}

std::vector<std::string> SingleFieldStatsBuilder::getFieldPaths() const {
    std::vector<std::string> paths;
    visitPathTreeNodes(
        _root.get(),
        [&](const PathNode* node, const std::string& path) {
            if (node->value && node->value->field) {
                paths.push_back(path);
            }
        },
        nullptr);
    return paths;
}

CompoundFieldStatsBuilder::CompoundFieldStatsBuilder(std::vector<FieldPath> fieldPaths,
                                                     const UUID& collectionUuid,
                                                     const CollatorInterface* collator)
    : _parsedPaths(normalizeCompoundFieldStatsKeyPaths(std::move(fieldPaths))),
      _collectionUuid(collectionUuid),
      _collator(collator),
      _ndv(_parsedPaths.size(), _collator) {}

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
                          "per path tuple",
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

CompoundFieldStatsBatchBuilder::CompoundFieldStatsBatchBuilder(
    std::vector<std::vector<FieldPath>> pathTuples,
    const UUID& collectionUuid,
    const CollatorInterface* collator) {
    _builders.reserve(pathTuples.size());
    for (auto& paths : pathTuples) {
        _builders.emplace_back(std::move(paths), collectionUuid, collator);
    }
}

void CompoundFieldStatsBatchBuilder::accumulate(const BSONObj& document) {
    for (auto& builder : _builders) {
        builder.accumulate(document);
    }
}

std::vector<CompoundFieldStatsDoc> CompoundFieldStatsBatchBuilder::getStats() const {
    std::vector<CompoundFieldStatsDoc> docs;
    docs.reserve(_builders.size());
    for (const auto& builder : _builders) {
        docs.push_back(builder.getStats());
    }
    return docs;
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
