#include "gtest/gtest.h"
#include "planner/planner.h"

namespace lbug {
namespace testing {

using planner::CorrelatedClause;
using planner::CorrelatedOptionalLegDecision;
using Strategy = CorrelatedOptionalLegDecision::Strategy;

// Per-clause rules of the correlated-leg decision. OPTIONAL MATCH's branch policy is tested in
// optional_match_strategy_test.cpp on default-constructed decisions.
TEST(CorrelatedLegDecisionTest, OptionalMatchRulesAreTheDefaults) {
    const CorrelatedOptionalLegDecision defaults;
    const auto decision =
        CorrelatedOptionalLegDecision::forClause(CorrelatedClause::OPTIONAL_MATCH, false, false);
    EXPECT_EQ(decision.clause, defaults.clause);
    EXPECT_EQ(decision.hintSelectsLegacyPath, defaults.hintSelectsLegacyPath);
    EXPECT_EQ(decision.unnestNeedsSelectivity, defaults.unnestNeedsSelectivity);
    EXPECT_EQ(decision.recursiveRelStaysCorrelated, defaults.recursiveRelStaysCorrelated);
    EXPECT_EQ(decision.usesPrimaryKeyLookup, defaults.usesPrimaryKeyLookup);
    EXPECT_FALSE(decision.legacyPath);
}

TEST(CorrelatedLegDecisionTest, HintSelectsLegacyPathOnlyForOptionalMatch) {
    const auto optional = CorrelatedClause::OPTIONAL_MATCH;
    const auto mergeCheck = CorrelatedOptionalLegDecision::forClause(optional, true, false);
    EXPECT_TRUE(mergeCheck.legacyPath);
    const auto hinted = CorrelatedOptionalLegDecision::forClause(optional, false, true);
    EXPECT_TRUE(hinted.legacyPath);
    for (auto clause : {CorrelatedClause::EXISTS, CorrelatedClause::COUNT}) {
        const auto hintedSubquery = CorrelatedOptionalLegDecision::forClause(clause, false, true);
        EXPECT_FALSE(hintedSubquery.legacyPath);
    }
}

TEST(CorrelatedLegDecisionTest, ExistsAndCountUnnestWheneverAnalysisSucceeds) {
    for (auto clause : {CorrelatedClause::EXISTS, CorrelatedClause::COUNT}) {
        auto decision = CorrelatedOptionalLegDecision::forClause(clause, false, false);
        decision.canUnnest = true;
        EXPECT_EQ(decision.decide(), Strategy::UNNEST_LEFT_JOIN);
        decision.hasRecursiveRel = true;
        EXPECT_EQ(decision.decide(), Strategy::UNNEST_LEFT_JOIN);
        decision.canUnnest = false;
        EXPECT_EQ(decision.decide(), Strategy::CORRELATED);
    }
}

TEST(CorrelatedLegDecisionTest, ExistsAndCountSkipPrimaryKeyLookup) {
    for (auto clause : {CorrelatedClause::EXISTS, CorrelatedClause::COUNT}) {
        auto decision = CorrelatedOptionalLegDecision::forClause(clause, false, false);
        decision.pkLookupEligible = true;
        EXPECT_EQ(decision.decide(), Strategy::CORRELATED);
        decision.canUnnest = true;
        EXPECT_EQ(decision.decide(), Strategy::UNNEST_LEFT_JOIN);
    }
}

} // namespace testing
} // namespace lbug
