// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/join_method.h"

#include "mongo/unittest/unittest.h"

namespace mongo::join_ordering {

TEST(JoinMethodTest, EnabledJoinMethodsDefaults) {
    EnabledJoinMethods enabledJoinMethods;
    ASSERT(enabledJoinMethods.all());
    ASSERT(enabledJoinMethods.any());
    ASSERT(enabledJoinMethods.enabled(JoinMethod::HJ));
    ASSERT(enabledJoinMethods.enabled(JoinMethod::INLJ));
    ASSERT(enabledJoinMethods.enabled(JoinMethod::NLJ));
}

TEST(JoinMethodTest, EnabledJoinMethodsOnly) {
    for (JoinMethod method : {JoinMethod::HJ, JoinMethod::INLJ, JoinMethod::NLJ}) {
        EnabledJoinMethods enabledJoinMethods = EnabledJoinMethods::only(method);
        ASSERT(!enabledJoinMethods.all());
        ASSERT(enabledJoinMethods.any());
        for (JoinMethod other : {JoinMethod::HJ, JoinMethod::INLJ, JoinMethod::NLJ}) {
            ASSERT_EQ(enabledJoinMethods.enabled(other), method == other);
        }
        ASSERT_EQ(enabledJoinMethods, EnabledJoinMethods::only(method));
    }
}

TEST(JoinMethodTest, EnabledJoinMethodsUnset) {
    EnabledJoinMethods enabledJoinMethods;
    enabledJoinMethods.unset(JoinMethod::HJ).unset(JoinMethod::NLJ);
    ASSERT_EQ(enabledJoinMethods, EnabledJoinMethods::only(JoinMethod::INLJ));
    enabledJoinMethods.unset(JoinMethod::INLJ);
    ASSERT(!enabledJoinMethods.any());
    ASSERT(!enabledJoinMethods.all());
}

TEST(JoinMethodTest, EnabledJoinMethodsEquality) {
    ASSERT_NE(EnabledJoinMethods::only(JoinMethod::HJ), EnabledJoinMethods::only(JoinMethod::INLJ));
    ASSERT_NE(EnabledJoinMethods::only(JoinMethod::HJ), EnabledJoinMethods::only(JoinMethod::NLJ));
    ASSERT_NE(EnabledJoinMethods::only(JoinMethod::INLJ),
              EnabledJoinMethods::only(JoinMethod::NLJ));
}

TEST(JoinMethodTest, JoinMethodStringRoundTrip) {
    for (JoinMethod method : {JoinMethod::HJ, JoinMethod::INLJ, JoinMethod::NLJ}) {
        ASSERT_EQ(joinMethodFromString(joinMethodToString(method)), method);
    }
    ASSERT_THROWS_CODE(joinMethodFromString("sortMergeJoin"), DBException, 12016300);
}

}  // namespace mongo::join_ordering
