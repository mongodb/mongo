// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_knobs/query_knob_plan_cache_hash.h"

#include "mongo/db/query/query_knobs/query_knob.h"
#include "mongo/db/query/query_knobs/query_knob_registry.h"
#include "mongo/db/query/query_knobs/query_knob_snapshot.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/overloaded_visitor.h"

#include <limits>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <boost/optional.hpp>

namespace mongo {
namespace {

// Returns the first knob that is part of the plan cache key.
QueryKnobId firstKnob() {
    return QueryKnobRegistry::instance().planCacheKeyKnobIds().front();
}

QueryKnobSnapshot defaultSnapshot() {
    return QueryKnobSnapshotCache::instance().getDefaults();
}

// Returns a snapshot with every knob at its default value, except 'id', which holds 'value'.
QueryKnobSnapshot snapshotWith(QueryKnobId id,
                               QueryKnobValue value,
                               KnobSource source = KnobSource::kSetParameter) {
    return std::move(QueryKnobSnapshotBuilder{defaultSnapshot()}.set(id, value, source)).build();
}

QueryKnobPlanCacheHash defaultKnobs() {
    return defaultSnapshot().planCacheHash();
}

// Returns knobs at their default values, except the first knob that is part of the plan cache key,
// which holds 'value'.
QueryKnobPlanCacheHash knobsWith(QueryKnobValue value) {
    return snapshotWith(firstKnob(), value).planCacheHash();
}

// Returns every registered knob that is part of the plan cache key.
std::vector<QueryKnobId> includedKnobs() {
    std::vector<QueryKnobId> ids;
    for (auto&& entry : QueryKnobRegistry::instance().entries()) {
        if (entry.affectsPlanCacheKey) {
            ids.push_back(entry.id);
        }
    }
    return ids;
}

// Returns a value of the same type as 'value' that is different from it. Steps down instead of up
// from the type's maximum, which some knobs use as their default, so as not to overflow.
QueryKnobValue otherValue(const QueryKnobValue& value) {
    return std::visit(OverloadedVisitor{
                          [](DeleteQueryKnobOverride) { return QueryKnobValue{0}; },
                          [](bool v) { return QueryKnobValue{!v}; },
                          [](const auto& v) {
                              using T = std::decay_t<decltype(v)>;
                              return QueryKnobValue{v < std::numeric_limits<T>::max() ? T(v + 1)
                                                                                      : T(v - 1)};
                          },
                      },
                      value);
}

TEST(QueryKnobPlanCacheHashTest, DefaultKnobsHashDeterministically) {
    const auto first = defaultKnobs();
    const auto second = defaultKnobs();
    ASSERT_TRUE(first == second);
    ASSERT_EQ(first.hash(), second.hash());
}

TEST(QueryKnobPlanCacheHashTest, EveryKnobIsPartOfTheKeyIfAndOnlyIfAnnotatedSo) {
    const auto defaults = defaultKnobs();
    const auto defaultValues = defaultSnapshot();
    for (auto&& entry : QueryKnobRegistry::instance().entries()) {
        const auto changed =
            snapshotWith(entry.id, otherValue(defaultValues.getValue(entry.id))).planCacheHash();
        ASSERT_EQ(changed == defaults, !entry.affectsPlanCacheKey) << entry.param->name();
        ASSERT_EQ(changed.hash() == defaults.hash(), !entry.affectsPlanCacheKey)
            << entry.param->name();
    }
}

TEST(QueryKnobPlanCacheHashTest, RestoringAKnobToItsDefaultRestoresTheKey) {
    const auto id = firstKnob();
    const auto defaultValue = defaultSnapshot().getValue(id);
    const auto restored =
        std::move(QueryKnobSnapshotBuilder{snapshotWith(id, otherValue(defaultValue))}.set(
                      id, defaultValue, KnobSource::kSetParameter))
            .build()
            .planCacheHash();
    ASSERT_TRUE(restored == defaultKnobs());
    ASSERT_EQ(restored.hash(), defaultKnobs().hash());
}

TEST(QueryKnobPlanCacheHashTest, SameValueForDifferentKnobsIsADifferentKey) {
    const auto ids = includedKnobs();
    ASSERT_GTE(ids.size(), 2u);
    const auto first = snapshotWith(ids[0], QueryKnobValue{12345}).planCacheHash();
    const auto second = snapshotWith(ids[1], QueryKnobValue{12345}).planCacheHash();
    ASSERT_FALSE(first == second);
    ASSERT_NE(first.hash(), second.hash());
}

TEST(QueryKnobPlanCacheHashTest, ZeroAndNegativeZeroAreTheSameKey) {
    const auto zero = knobsWith(QueryKnobValue{0.0});
    const auto negativeZero = knobsWith(QueryKnobValue{-0.0});
    ASSERT_TRUE(zero == negativeZero);
    ASSERT_EQ(zero.hash(), negativeZero.hash());
}

TEST(QueryKnobPlanCacheHashTest, CopiesAndClonesAreEqual) {
    const auto snapshot = snapshotWith(firstKnob(), QueryKnobValue{7});
    const auto knobs = snapshot.planCacheHash();
    const QueryKnobPlanCacheHash copy = knobs;
    const QueryKnobSnapshot snapshotCopy = snapshot;
    const auto fromSnapshotCopy = snapshotCopy.planCacheHash();
    const auto fromClone = snapshot.clone().planCacheHash();
    ASSERT_TRUE(knobs == copy);
    ASSERT_TRUE(knobs == fromSnapshotCopy);
    ASSERT_TRUE(knobs == fromClone);
    ASSERT_EQ(knobs.hash(), copy.hash());
    ASSERT_EQ(knobs.hash(), fromSnapshotCopy.hash());
    ASSERT_EQ(knobs.hash(), fromClone.hash());
}

TEST(QueryKnobPlanCacheHashTest, KnobsOutliveTheSnapshotTheyCameFrom) {
    boost::optional<QueryKnobSnapshot> snapshot{snapshotWith(firstKnob(), QueryKnobValue{7})};
    const auto knobs = snapshot->planCacheHash();
    const auto expected = knobs.hash();
    snapshot.reset();
    ASSERT_EQ(knobs.hash(), expected);
    ASSERT_TRUE(knobs == knobsWith(QueryKnobValue{7}));
}

TEST(QueryKnobPlanCacheHashTest, KnobSourceDoesNotAffectTheKey) {
    const auto id = firstKnob();
    const auto fromDefault =
        snapshotWith(id, QueryKnobValue{7}, KnobSource::kDefault).planCacheHash();
    const auto fromSetParameter =
        snapshotWith(id, QueryKnobValue{7}, KnobSource::kSetParameter).planCacheHash();
    const auto fromQuerySettings =
        snapshotWith(id, QueryKnobValue{7}, KnobSource::kQuerySettings).planCacheHash();
    ASSERT_TRUE(fromDefault == fromSetParameter);
    ASSERT_TRUE(fromDefault == fromQuerySettings);
    ASSERT_EQ(fromDefault.hash(), fromSetParameter.hash());
    ASSERT_EQ(fromDefault.hash(), fromQuerySettings.hash());
}

TEST(QueryKnobPlanCacheHashCacheTest, UpdatingAKnobChangesTheKeyAndRestoringItRestoresIt) {
    const auto id = firstKnob();
    const auto defaultValue = defaultSnapshot().getValue(id);
    QueryKnobSnapshotCache cache{defaultSnapshot()};
    const auto initial = cache.getSnapshot().planCacheHash();

    cache.updateKnobValue(id, otherValue(defaultValue), KnobSource::kSetParameter);
    const auto updated = cache.getSnapshot().planCacheHash();
    ASSERT_NE(updated.hash(), initial.hash());
    ASSERT_FALSE(updated == initial);

    cache.updateKnobValue(id, defaultValue, KnobSource::kDefault);
    const auto restored = cache.getSnapshot().planCacheHash();
    ASSERT_EQ(restored.hash(), initial.hash());
    ASSERT_TRUE(restored == initial);
}

TEST(QueryKnobPlanCacheHashCacheTest, UpdateDoesNotMutateKnobsAlreadyHeld) {
    const auto id = firstKnob();
    QueryKnobSnapshotCache cache{defaultSnapshot()};
    const auto before = cache.getSnapshot().planCacheHash();

    cache.updateKnobValue(id, QueryKnobValue{99}, KnobSource::kSetParameter);

    ASSERT_TRUE(before == defaultKnobs());
    ASSERT_FALSE(before == cache.getSnapshot().planCacheHash());
    ASSERT_TRUE(cache.getSnapshot().planCacheHash() == knobsWith(QueryKnobValue{99}));
}

}  // namespace
}  // namespace mongo
