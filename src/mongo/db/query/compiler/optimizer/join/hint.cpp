// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/hint.h"

#include "mongo/db/query/compiler/optimizer/join/join_graph.h"
#include "mongo/db/query/compiler/optimizer/join/join_method.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryJoin
namespace mongo::join_ordering {
namespace {
bool isHintValid(const JoinHint& hint) {
    // Must specify at least one field in a hint.
    return hint.isLeftChild || hint.method || hint.node;
}

/**
 * Validates that the enumeration strategy 'mode' has two properties- strictly ascending, and no two
 * consecutive modes are the same.
 */
bool isEnumerationModeValid(const std::vector<SubsetLevelMode>& modes) {
    if (modes.size() < 1) {
        // Must have at least one entry.
        return false;
    }

    if (modes[0].level() != 0) {
        // First entry must specify how we should start enumeration from the 1st subset.
        return false;
    }

    NodeSet seenNodes;
    if (modes[0].specifiesNode()) {
        seenNodes.set(modes[0].baseNode());
    }

    for (size_t i = 1; i < modes.size(); i++) {
        if (modes[i - 1].level() >= modes[i].level()) {
            // Not strictly ascending.
            return false;
        }

        if (modes[i].specifiesHint() && modes[i].specifiesNode()) {
            if (seenNodes.test(modes[i].baseNode())) {
                // We can't hint on joining with the same node twice.
                return false;
            }

            if (modes[i].level() - modes[i - 1].level() != 1) {
                // If previous mode specifies a node, the current level must be the previous
                // level + 1.
                return false;
            }

            seenNodes.set(modes[i].baseNode());
            continue;
        }

        // Check if two consecutive levels are duplicates.
        if (modes[i - 1].mode() == modes[i].mode() &&
            modes[i - 1].specifiesHint() == modes[i].specifiesHint()) {
            if (!modes[i - 1].specifiesHint()) {
                // If neither has a hint, they're the same.
                return false;
            }
            if (modes[i].hint() == modes[i - 1].hint()) {
                // If both have the same hint, they're duplicates.
                return false;
            }
        }
    }
    return true;
}

void uassertExpectedType(const BSONElement& elem, BSONType expected) {
    uassert(12016301,
            str::stream() << "Expected " << elem.fieldName() << " to be of type "
                          << typeName(expected) << ", found " << typeName(elem.type()),
            elem.type() == expected);
}

}  // namespace

std::string planEnumModeToString(PlanEnumerationMode mode) {
    switch (mode) {
        case PlanEnumerationMode::CHEAPEST:
            return "CHEAPEST";
        case PlanEnumerationMode::ALL:
            return "ALL";
    }
    MONGO_UNREACHABLE_TASSERT(11458204);
}

PlanEnumerationMode planEnumModeFromString(const std::string& mode) {
    if (mode == "CHEAPEST") {
        return PlanEnumerationMode::CHEAPEST;
    }
    uassert(12016302, str::stream() << "Unexpected join enumeration mode " << mode, mode == "ALL");
    return PlanEnumerationMode::ALL;
}

PlanTreeShape planShapeFromString(const std::string& shape) {
    if (shape == "leftDeep") {
        return PlanTreeShape::LEFT_DEEP;
    } else if (shape == "rightDeep") {
        return PlanTreeShape::RIGHT_DEEP;
    }
    uassert(12016303, str::stream() << "Unexpected join plan shape " << shape, shape == "zigZag");
    return PlanTreeShape::ZIG_ZAG;
}

std::string planShapeToString(PlanTreeShape shape) {
    switch (shape) {
        case PlanTreeShape::LEFT_DEEP:
            return "leftDeep";
        case PlanTreeShape::RIGHT_DEEP:
            return "rightDeep";
        case PlanTreeShape::ZIG_ZAG:
            return "zigZag";
    }

    MONGO_UNREACHABLE_TASSERT(12016304);
}

SubsetLevelMode::SubsetLevelMode(size_t level,
                                 PlanEnumerationMode mode,
                                 boost::optional<JoinHint> hint)
    : _level(level), _mode(mode), _hint(std::move(hint)) {
    if (_hint) {
        tassert(11987001, "Expected a valid hint", isHintValid(*_hint));
    }
}

BSONObj JoinHint::toBSON() const {
    BSONObjBuilder bob;
    if (node) {
        bob << "node" << *node;
    }
    if (method) {
        bob << "method" << joinMethodToString(*method);
    }
    if (isLeftChild.has_value()) {
        bob << "isLeftChild" << *isLeftChild;
    }
    return bob.obj();
}

JoinHint JoinHint::fromBSON(const BSONObj& obj) {
    JoinHint hint;
    for (auto elem : obj) {
        if (elem.fieldNameStringData() == "node") {
            uassertExpectedType(elem, BSONType::numberInt);
            auto i = elem.numberInt();
            uassert(12016305,
                    str::stream() << "Expected 'node' to be in range [0, " << kHardMaxNodesInJoin
                                  << "), found " << i,
                    i >= 0 && static_cast<size_t>(i) < kHardMaxNodesInJoin);
            hint.node = i;
        } else if (elem.fieldNameStringData() == "method") {
            uassertExpectedType(elem, BSONType::string);
            hint.method = joinMethodFromString(elem.String());
        } else if (elem.fieldNameStringData() == "isLeftChild") {
            uassertExpectedType(elem, BSONType::boolean);
            hint.isLeftChild = elem.boolean();
        } else {
            uasserted(12016306,
                      str::stream()
                          << "Unexpected field '" << elem.fieldName() << "' for join hint.");
        }
    }
    uassert(12016307, "Provided hint was not valid", isHintValid(hint));
    return hint;
}

BSONObj SubsetLevelMode::toBSON() const {
    BSONObjBuilder bob;
    bob << "level" << (int)_level << "mode" << planEnumModeToString(_mode);
    if (_hint) {
        bob << "hint" << _hint->toBSON();
    }
    return bob.obj();
}

SubsetLevelMode SubsetLevelMode::fromBSON(const BSONObj& obj) {
    boost::optional<size_t> level;
    boost::optional<PlanEnumerationMode> mode;
    boost::optional<JoinHint> hint;
    for (auto elem : obj) {
        if (elem.fieldNameStringData() == "level") {
            uassertExpectedType(elem, BSONType::numberInt);
            auto i = elem.numberInt();
            uassert(12016308, "Expectected 'level' to be non-negative", i >= 0);
            level = i;
        } else if (elem.fieldNameStringData() == "mode") {
            uassertExpectedType(elem, BSONType::string);
            mode = planEnumModeFromString(elem.String());
        } else if (elem.fieldNameStringData() == "hint") {
            uassertExpectedType(elem, BSONType::object);
            hint = JoinHint::fromBSON(elem.Obj());
        } else {
            uasserted(12016309,
                      str::stream() << "Unexpected field '" << elem.fieldNameStringData()
                                    << "' for subset level mode.");
        }
    }

    uassert(12016310, "Expected both mode & level to be initialized", mode && level);
    return SubsetLevelMode(*level, *mode, std::move(hint));
}

PerSubsetLevelEnumerationMode::PerSubsetLevelEnumerationMode(PlanEnumerationMode mode)
    : _modes{{0, mode}} {}

PerSubsetLevelEnumerationMode::PerSubsetLevelEnumerationMode(std::vector<SubsetLevelMode> modes)
    : _modes{std::move(modes)} {
    tassert(11391600, "Expected valid enumeration mode", isEnumerationModeValid(_modes));
}

BSONObj PerSubsetLevelEnumerationMode::toBSON() const {
    BSONArrayBuilder bab;
    for (auto&& m : _modes) {
        bab << m.toBSON();
    }
    return bab.arr();
}

PerSubsetLevelEnumerationMode PerSubsetLevelEnumerationMode::fromBSON(const BSONObj& obj) {
    std::vector<SubsetLevelMode> modes;
    for (auto elem : obj) {
        uassertExpectedType(elem, BSONType::object);
        modes.push_back(SubsetLevelMode::fromBSON(elem.Obj()));
    }
    uassert(12016311, "Expected valid enumeration mode", isEnumerationModeValid(modes));
    return {modes};
}

EnumerationStrategy EnumerationStrategy::make(PlanTreeShape planShape,
                                              PerSubsetLevelEnumerationMode mode,
                                              EnabledJoinMethods joinMethods,
                                              bool enableHJOrderPruning) {
    static Rarely sampler;
    if (!joinMethods.any()) {
        if (sampler.tick()) {
            LOGV2_WARNING(13827600,
                          "Conflicting join method settings; at least one join method must be "
                          "enabled, ignoring join method setting.");
        }
        joinMethods = EnabledJoinMethods{};
    }

    if (!joinMethods.enabled(JoinMethod::HJ) && planShape == PlanTreeShape::RIGHT_DEEP) {
        if (sampler.tick()) {
            LOGV2_WARNING(
                13827601,
                "Conflicting join method & shape settings; cannot generate a tree with "
                "no hash joins that is right-deep. Ignoring tree shape & join method settings.");
        }
        joinMethods = EnabledJoinMethods{};
        planShape = PlanTreeShape::ZIG_ZAG;
    }

    return EnumerationStrategy(
        std::move(planShape), std::move(mode), std::move(joinMethods), enableHJOrderPruning);
}

BSONObj EnumerationStrategy::toBSON() const {
    BSONObjBuilder bob;
    bob << "planShape" << planShapeToString(planShape) << "perSubsetLevelMode" << mode.toBSON()
        << "enableHJOrderPruning" << enableHJOrderPruning;
    if (!joinMethods.all()) {
        BSONObjBuilder joinMethodsBob = bob.subobjStart("joinMethods");
        joinMethodsBob << "hashJoin" << joinMethods.enabled(JoinMethod::HJ) << "nestedLoopJoin"
                       << joinMethods.enabled(JoinMethod::NLJ) << "indexedNestedLoopJoin"
                       << joinMethods.enabled(JoinMethod::INLJ);
        joinMethodsBob.done();
    }
    return bob.obj();
}

EnumerationStrategy EnumerationStrategy::fromBSON(const BSONObj& obj) {
    PlanTreeShape planShape = PlanTreeShape::ZIG_ZAG;
    bool enableHJOrderPruning = false;
    EnabledJoinMethods joinMethods;
    boost::optional<PerSubsetLevelEnumerationMode> mode;

    uassert(12016312, "Expected field to be set in enumeration strategy", !obj.isEmpty());
    for (auto elem : obj) {
        if (elem.fieldNameStringData() == "planShape") {
            uassertExpectedType(elem, BSONType::string);
            planShape = planShapeFromString(elem.String());
        } else if (elem.fieldNameStringData() == "perSubsetLevelMode") {
            uassert(12016317,
                    str::stream() << "Expected 'perSubsetLevelMode' to be an array",
                    elem.isABSONObj());
            auto obj = elem.Obj();
            mode = PerSubsetLevelEnumerationMode::fromBSON(obj);
        } else if (elem.fieldNameStringData() == "enableHJOrderPruning") {
            uassert(12016313,
                    "Expected 'enableHJOrderPruning' value to be a boolean",
                    elem.type() == BSONType::boolean);
            enableHJOrderPruning = elem.boolean();
        } else if (elem.fieldNameStringData() == "joinMethods") {
            uassert(12380760,
                    "Expected 'joinMethods' to be an object",
                    elem.type() == BSONType::object);
            for (auto&& methodElem : elem.Obj()) {
                uassert(12380761,
                        str::stream() << "Expected '" << methodElem.fieldNameStringData()
                                      << "' to be a boolean",
                        methodElem.type() == BSONType::boolean);
                if (methodElem.fieldNameStringData() == "hashJoin") {
                    if (!methodElem.boolean()) {
                        joinMethods.unset(JoinMethod::HJ);
                    }
                } else if (methodElem.fieldNameStringData() == "nestedLoopJoin") {
                    if (!methodElem.boolean()) {
                        joinMethods.unset(JoinMethod::NLJ);
                    }
                } else if (methodElem.fieldNameStringData() == "indexedNestedLoopJoin") {
                    if (!methodElem.boolean()) {
                        joinMethods.unset(JoinMethod::INLJ);
                    }
                } else {
                    uasserted(12380763,
                              str::stream() << "Unexpected join method '"
                                            << methodElem.fieldNameStringData() << "'");
                }
            }
        } else {
            uasserted(12016314,
                      str::stream() << "Unexpected field '" << elem.fieldNameStringData()
                                    << "' for enumeration strategy");
        }
    }

    if (!mode) {
        mode = PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST);
    }

    return EnumerationStrategy(
        planShape, std::move(*mode), std::move(joinMethods), enableHJOrderPruning);
}

}  // namespace mongo::join_ordering
