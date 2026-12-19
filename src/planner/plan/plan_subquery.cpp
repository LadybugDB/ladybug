#include <unordered_set>

#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/subquery_expression.h"
#include "binder/expression_visitor.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/operator_properties.h"
#include "planner/plan_subquery_helpers.h"
#include "planner/planner.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

static expression_vector getOuterBoundNodeIDs(const QueryGraphCollection& collection,
    const Schema& outerSchema) {
    expression_vector nodeIDs;
    for (auto& node : collection.getQueryNodes()) {
        if (outerSchema.isExpressionInScope(*node->getInternalID())) {
            nodeIDs.push_back(node->getInternalID());
        }
    }
    return nodeIDs;
}

expression_vector Planner::getCorrelatedExprs(const QueryGraphCollection& collection,
    const expression_vector& predicates, Schema* outerSchema) {
    expression_vector result;
    for (auto& predicate : predicates) {
        for (auto& expression : getDependentExprs(predicate, *outerSchema)) {
            result.push_back(expression);
        }
    }
    for (auto& nodeID : getOuterBoundNodeIDs(collection, *outerSchema)) {
        result.push_back(nodeID);
    }
    return ExpressionUtil::removeDuplication(result);
}

// An equality with a constant (variable-free) side, e.g. a re-stated outer filter such
// as a.ID = 123 inside OPTIONAL MATCH, is a filter rather than a correlated join
// condition: the literal side can never serve as an unnestable join key. Treating it as
// correlated fails analysis and needlessly blocks unnesting (forcing expression-scan +
// full-scan plans). Keep it as a filter inside the subplan instead.
// The variable side must reference the inner query graph: a constant predicate over a
// variable that does not occur inside (e.g. an outer-only filter visible to an EXISTS
// subquery) cannot be applied there and must stay correlated, otherwise it is silently
// dropped and unnesting produces wrong results.
static bool isRoutableConstantEquality(const std::shared_ptr<Expression>& predicate,
    const binder::QueryGraphCollection& collection) {
    if (predicate->expressionType != common::ExpressionType::EQUALS) {
        return false;
    }
    std::unordered_set<std::string> innerNames;
    for (auto& node : collection.getQueryNodes()) {
        innerNames.insert(node->getUniqueName());
    }
    for (auto& rel : collection.getQueryRels()) {
        innerNames.insert(rel->getUniqueName());
    }
    bool hasConstantSide = false;
    for (auto i = 0u; i < 2u; ++i) {
        auto collector = DependentVarNameCollector();
        collector.visit(predicate->getChild(i));
        if (collector.getVarNames().empty()) {
            hasConstantSide = true;
            continue;
        }
        for (auto& varName : collector.getVarNames()) {
            if (!innerNames.contains(varName)) {
                return false;
            }
        }
    }
    return hasConstantSide;
}

class SubqueryPredicatePullUpAnalyzer {
public:
    // When routeConstantEqualities is false, constant-equality predicates keep the legacy
    // treatment (correlated), so analysis behaves exactly as before the unnesting change.
    // Used on the legacy path (see CorrelatedOptionalLegDecision::legacyPath).
    SubqueryPredicatePullUpAnalyzer(const Schema& schema,
        const QueryGraphCollection& queryGraphCollection, bool routeConstantEqualities)
        : schema{schema}, queryGraphCollection{queryGraphCollection},
          routeConstantEqualities{routeConstantEqualities} {}

    bool analyze(const expression_vector& predicates) {
        expression_vector correlatedPredicates;
        for (auto& predicate : predicates) {
            if (getDependentExprs(predicate, schema).empty() ||
                (routeConstantEqualities &&
                    isRoutableConstantEquality(predicate, queryGraphCollection))) {
                nonCorrelatedPredicates.push_back(predicate);
            } else {
                correlatedPredicates.push_back(predicate);
            }
        }
        for (auto predicate : correlatedPredicates) {
            auto [left, right] = analyze(predicate);
            if (left == nullptr) {
                return false;
            }
            joinConditions.emplace_back(left, right);
        }
        for (auto& nodeID : getOuterBoundNodeIDs(queryGraphCollection, schema)) {
            joinConditions.emplace_back(nodeID, nodeID);
        }
        return true;
    }

    expression_vector getNonCorrelatedPredicates() const { return nonCorrelatedPredicates; }
    std::vector<binder::expression_pair> getJoinConditions() const { return joinConditions; }

    expression_vector getCorrelatedInternalIDs() const {
        return getOuterBoundNodeIDs(queryGraphCollection, schema);
    }

private:
    expression_pair analyze(std::shared_ptr<Expression> predicate) {
        if (predicate->expressionType != common::ExpressionType::EQUALS) {
            return {nullptr, nullptr};
        }
        auto left = predicate->getChild(0);
        auto right = predicate->getChild(1);
        if (isUnnestableJoinCondition(*left, *right)) {
            return {left, right};
        }
        if (isUnnestableJoinCondition(*right, *left)) {
            return {right, left};
        }
        return {nullptr, nullptr};
    }

    bool isUnnestableJoinCondition(const Expression& left, const Expression& right) {
        return right.expressionType == ExpressionType::PROPERTY &&
               schema.isExpressionInScope(left) && !schema.isExpressionInScope(right);
    }

private:
    const Schema& schema;
    const QueryGraphCollection& queryGraphCollection;
    bool routeConstantEqualities;

    expression_vector nonCorrelatedPredicates;
    std::vector<binder::expression_pair> joinConditions;
};

// Delegates to the centralized exhaustive trait table in operator_properties.h
// (no default label, -Wswitch enforced per #935).
bool isNullFreeOperator(LogicalOperatorType type) {
    return getStaticOperatorTraits(type).nullSupply == NullSupplyBehavior::NEVER_NULLS;
}

// Unnesting re-plans the leg on its own and joins afterward. That wins when the inner plan is
// selective on its own, i.e. every correlated node carries a constant filter inside the clause
// (e.g. LDBC SNB complex-14's legs filter a.ID and b.ID). When the selectivity comes only from
// the outer bindings, the standalone inner plan scans everything (e.g. LDBC SNB complex-7's
// like-branches would read all persons' likes), and the correlated plan with outer-driven semi
// masks wins.
static bool isInnerSelective(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, const Schema& outerSchema) {
    std::unordered_set<std::string> constFilteredVars;
    for (auto& pred : predicates) {
        if (!isRoutableConstantEquality(pred, queryGraphCollection)) {
            continue;
        }
        auto collector = DependentVarNameCollector();
        collector.visit(pred);
        // Note: getVarNames() returns by value, so bind it once. Calling it twice for
        // begin()/end() would make the insert range span two different temporaries
        // (undefined behavior: the loop can spin forever or walk freed memory).
        auto predVarNames = collector.getVarNames();
        constFilteredVars.insert(predVarNames.begin(), predVarNames.end());
    }
    for (auto& node : queryGraphCollection.getQueryNodes()) {
        if (outerSchema.isExpressionInScope(*node->getInternalID()) &&
            !constFilteredVars.contains(node->getUniqueName())) {
            return false;
        }
    }
    return true;
}

static bool hasCrossVariableJoin(const std::vector<expression_pair>& joinConditions) {
    for (auto& [probeKey, buildKey] : joinConditions) {
        if (probeKey->getUniqueName() != buildKey->getUniqueName()) {
            return true;
        }
    }
    return false;
}

// The join back to the outer rows matches NULL keys, but a NULL node matches nothing. A bound node
// written as its own part next to other parts is skipped or read from the ExpressionsScan alone
// (see planQueryGraphCollection), so in every clause nothing else drops it when NULL, and it is
// dropped before the leg's predicates see it. A pattern that is one bare part needs no filter here:
// EXISTS and COUNT filter every bound node after the leg, and in OPTIONAL MATCH the part adds
// nothing to the row, a path over a NULL node is NULL, and the binder rejects such a MERGE.
static expression_vector getBarePartNodeIDs(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& correlatedExprs) {
    expression_vector nodeIDs;
    if (queryGraphCollection.getNumQueryGraphs() == 1) {
        return nodeIDs;
    }
    expression_set correlated{correlatedExprs.begin(), correlatedExprs.end()};
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        if (queryGraph->getNumQueryRels() > 0) {
            continue;
        }
        for (auto& node : queryGraph->getQueryNodes()) {
            if (correlated.contains(node->getInternalID())) {
                nodeIDs.push_back(node->getInternalID());
            }
        }
    }
    return nodeIDs;
}

CorrelatedOptionalLegDecision CorrelatedOptionalLegDecision::forClause(CorrelatedClause clause,
    bool isMergeCheck, bool hasHint) {
    CorrelatedOptionalLegDecision decision;
    decision.clause = clause;
    if (clause != CorrelatedClause::OPTIONAL_MATCH) {
        decision.hintSelectsLegacyPath = false;
        decision.unnestNeedsSelectivity = false;
        decision.recursiveRelStaysCorrelated = false;
        decision.usesPrimaryKeyLookup = false;
    }
    decision.legacyPath = isMergeCheck || (hasHint && decision.hintSelectsLegacyPath);
    return decision;
}

CorrelatedLegPlan Planner::planCorrelatedLeg(CorrelatedOptionalLegDecision decision,
    const QueryGraphCollection& queryGraphCollection, const expression_vector& predicates,
    const expression_vector& correlatedExprs, std::shared_ptr<BoundJoinHintNode> hint,
    LogicalPlan& outerPlan) {
    using Strategy = CorrelatedOptionalLegDecision::Strategy;
    const auto& outerSchema = *outerPlan.getSchema();
    // The legacy path keeps constant equalities correlated: rerouting them breaks MERGE's
    // existence mark (node-pattern values such as a.ID = 100 must stay on the outer join), and
    // an OPTIONAL MATCH hint pins a join order that only exists under legacy analysis. A hinted
    // EXISTS or COUNT is not on the legacy path (hintSelectsLegacyPath) and keeps the rerouting.
    auto analyzer =
        SubqueryPredicatePullUpAnalyzer(outerSchema, queryGraphCollection, !decision.legacyPath);
    decision.canUnnest = analyzer.analyze(predicates);
    if (decision.canUnnest) {
        decision.innerSelective = isInnerSelective(queryGraphCollection, predicates, outerSchema);
        decision.hasCrossVariableJoin = hasCrossVariableJoin(analyzer.getJoinConditions());
    }
    decision.hasRecursiveRel = hasRecursiveRel(queryGraphCollection);
    if (decision.usesPrimaryKeyLookup) {
        // Pure eligibility check (no plan mutation); the builder below revalidates.
        std::shared_ptr<Expression> pkLookupKey;
        expression_vector pkLookupResiduals;
        decision.pkLookupEligible = findCorrelatedPrimaryKeyLookupKey(queryGraphCollection,
            predicates, correlatedExprs, outerSchema, pkLookupKey, pkLookupResiduals);
    }
    auto info = QueryGraphPlanningInfo();
    info.hint = std::move(hint);
    info.corrExprsCard = outerPlan.getCardinality();
    CorrelatedLegPlan leg;
    leg.decision = decision;
    const auto strategy = decision.decide();
    if (strategy == Strategy::UNNEST_LEFT_JOIN) {
        info.subqueryType = SubqueryPlanningType::UNNEST_CORRELATED;
        info.corrExprs = analyzer.getCorrelatedInternalIDs();
        info.predicates = analyzer.getNonCorrelatedPredicates();
        leg.innerPlan = planQueryGraphCollectionInNewContext(queryGraphCollection, info);
        leg.joinConditions = analyzer.getJoinConditions();
        leg.planningType = SubqueryPlanningType::UNNEST_CORRELATED;
        return leg;
    }
    // Replay: the inner side reads the correlated expressions from an EXPRESSIONS_SCAN over the
    // accumulated outer plan. A single node matched by primary key against outer expressions
    // needs no table scan: it probes the PK index per outer binding (Left Join semantics
    // preserved by PK uniqueness). The generic replay is also the safe fallback if a PK-eligible
    // leg ever fails to build (eligibility and builder agree by construction; see
    // findCorrelatedPrimaryKeyLookupKey).
    if (strategy != Strategy::PRIMARY_KEY_LOOKUP ||
        !tryPlanCorrelatedPrimaryKeyLookup(queryGraphCollection, predicates, correlatedExprs,
            outerSchema, info.corrExprsCard, leg.innerPlan)) {
        info.subqueryType = SubqueryPlanningType::CORRELATED;
        info.corrExprs = correlatedExprs;
        info.predicates = predicates;
        info.notNullNodeIDs = getBarePartNodeIDs(queryGraphCollection, correlatedExprs);
        leg.innerPlan = planQueryGraphCollectionInNewContext(queryGraphCollection, info);
        if (decision.clause != CorrelatedClause::OPTIONAL_MATCH) {
            appendBoundNodeNotNullFilters(queryGraphCollection, correlatedExprs,
                info.notNullNodeIDs, leg.innerPlan);
        }
    }
    for (auto& expr : correlatedExprs) {
        leg.joinConditions.emplace_back(expr, expr);
    }
    leg.planningType = SubqueryPlanningType::CORRELATED;
    appendAccumulate(correlatedExprs, outerPlan);
    return leg;
}

void Planner::appendUncorrelatedLegJoin(AccumulateType accumulateType,
    std::shared_ptr<Expression> mark, const LogicalPlan& innerPlan, LogicalPlan& outerPlan) {
    if (outerPlan.hasUpdate()) {
        appendAccCrossProduct(accumulateType, std::move(mark), outerPlan, innerPlan, outerPlan);
    } else {
        appendCrossProduct(accumulateType, std::move(mark), outerPlan, innerPlan, outerPlan);
    }
}

void Planner::appendCorrelatedLegJoin(CorrelatedLegPlan& leg, std::shared_ptr<Expression> mark,
    LogicalPlan& outerPlan) {
    const auto& decision = leg.decision;
    const auto& joinConditions = leg.joinConditions;
    auto& innerPlan = leg.innerPlan;
    // With writes in the outer plan, the outer plan is accumulated and the inner plan runs after
    // it, so the leg reads the writes.
    const auto afterOuterWrites = outerPlan.hasUpdate();
    if (afterOuterWrites) {
        tryAppendAccumulate(outerPlan);
    }
    switch (decision.clause) {
    case CorrelatedClause::OPTIONAL_MATCH: {
        appendHashJoin(joinConditions, JoinType::LEFT, std::move(mark), outerPlan, innerPlan,
            outerPlan);
    } break;
    case CorrelatedClause::EXISTS: {
        appendMarkJoin(joinConditions, mark, outerPlan, innerPlan, outerPlan);
    } break;
    case CorrelatedClause::COUNT: {
        appendHashJoin(joinConditions, JoinType::COUNT, nullptr /* mark */, outerPlan, innerPlan,
            outerPlan);
    } break;
    }
    auto& join = outerPlan.getLastOperator()->cast<LogicalHashJoin>();
    if (afterOuterWrites) {
        join.getSIPInfoUnsafe().direction = SIPDirection::PROBE_TO_BUILD;
    }
    if (leg.planningType == SubqueryPlanningType::CORRELATED) {
        // Correlated decorrelation joins each outer row back to its own EXPRESSIONS_SCAN
        // replay, so NULL correlated bindings must match (IS NOT DISTINCT FROM); see #1755.
        join.setMatchNullKeys(true);
    }
}

void Planner::planOptionalMatch(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, std::shared_ptr<Expression> mark,
    std::shared_ptr<Expression> matchedFlag, LogicalPlan& leftPlan,
    std::shared_ptr<BoundJoinHintNode> hint) {
    expression_vector legPredicates = predicates;
    auto decision = CorrelatedOptionalLegDecision::forClause(CorrelatedClause::OPTIONAL_MATCH,
        mark != nullptr /* isMergeCheck */, hint != nullptr);
    // The legacy path (MERGE existence checks and explicit join hints) also skips the
    // collect-membership rewrite.
    if (!leftPlan.isEmpty() && !decision.legacyPath) {
        // Unnest COLLECT-then-IN into (group key, element) rows before anything else;
        // on success legPredicates holds equalities and leftPlan carries element rows.
        tryUnnestCollectMembership(queryGraphCollection, legPredicates, leftPlan);
    }
    expression_vector correlatedExprs;
    if (!leftPlan.isEmpty()) {
        correlatedExprs =
            getCorrelatedExprs(queryGraphCollection, legPredicates, leftPlan.getSchema());
    }
    // A matched flag belongs to a path over a node bound before the clause, so the leg is
    // correlated on that node.
    DASSERT(matchedFlag == nullptr || !correlatedExprs.empty());
    auto info = QueryGraphPlanningInfo();
    info.hint = hint;
    if (leftPlan.isEmpty()) {
        // Optional match is the first clause, e.g. OPTIONAL MATCH <pattern> RETURN *
        info.predicates = legPredicates;
        auto plan = planQueryGraphCollection(queryGraphCollection, info);
        leftPlan.setLastOperator(plan.getLastOperator());
        appendOptionalAccumulate(mark, leftPlan);
        return;
    }
    if (correlatedExprs.empty()) {
        // Plan uncorrelated subquery (think of this as a CTE)
        info.predicates = legPredicates;
        auto rightPlan = planQueryGraphCollection(queryGraphCollection, info);
        appendUncorrelatedLegJoin(AccumulateType::OPTIONAL_, std::move(mark), rightPlan, leftPlan);
        return;
    }
    auto leg = planCorrelatedLeg(decision, queryGraphCollection, legPredicates, correlatedExprs,
        std::move(hint), leftPlan);
    if (matchedFlag != nullptr) {
        appendMatchedFlag(matchedFlag, leg.innerPlan);
    }
    appendCorrelatedLegJoin(leg, std::move(mark), leftPlan);
}

// The leg computes the flag as a TRUE literal under the flag's unique name; expressions that read
// the flag find its column by that name.
void Planner::appendMatchedFlag(const std::shared_ptr<Expression>& matchedFlag, LogicalPlan& plan) {
    auto expressions = plan.getSchema()->getExpressionsInScope();
    expressions.push_back(
        std::make_shared<LiteralExpression>(Value(true), matchedFlag->getUniqueName()));
    appendProjection(expressions, plan);
}

void Planner::planRegularMatch(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, LogicalPlan& leftPlan,
    std::shared_ptr<BoundJoinHintNode> hint) {
    // Correlated subqueries and OPTIONAL MATCH use dedicated join planning paths. Extending this
    // lookup to them requires a rewrite that preserves their Mark/Left Join semantics.
    if (tryPlanQueryPrimaryKeyLookup(queryGraphCollection, predicates, leftPlan)) {
        return;
    }
    // Property collect-membership with a PK-seeded chain (e.g. Q12's tag.ID IN tags):
    // consumes the whole leg when applicable.
    if (tryPlanPropertySeededChain(queryGraphCollection, predicates, leftPlan)) {
        return;
    }
    // Scalar-seeded chain for correlated PK equalities (e.g. Q6's t.ID = knownTagId).
    if (tryPlanScalarSeededChain(queryGraphCollection, predicates, leftPlan)) {
        return;
    }
    // Bound expand (generalized lookup join for adjacency): single-hop leg with one
    // bound end as correlated CSR extend. Same small-outer INLJ contract as PK
    // lookups; falls back to scan + hash join otherwise (e.g. IC5's 3k-row outer
    // after #1618).
    if (hint == nullptr && tryPlanBoundExpand(queryGraphCollection, predicates, leftPlan)) {
        return;
    }
    expression_vector predicatesToPushDown, predicatesToPullUp;
    // E.g. MATCH (a) WITH COUNT(*) AS s MATCH (b) WHERE b.age > s
    // "b.age > s" should be pulled up after both MATCH clauses are joined.
    for (auto& predicate : predicates) {
        if (getDependentExprs(predicate, *leftPlan.getSchema()).empty()) {
            predicatesToPushDown.push_back(predicate);
        } else {
            predicatesToPullUp.push_back(predicate);
        }
    }
    auto correlatedExprs =
        getCorrelatedExprs(queryGraphCollection, predicatesToPushDown, leftPlan.getSchema());
    auto joinNodeIDs =
        ExpressionUtil::getExpressionsWithDataType(correlatedExprs, LogicalTypeID::INTERNAL_ID);
    auto info = QueryGraphPlanningInfo();
    info.predicates = predicatesToPushDown;
    info.hint = hint;
    if (joinNodeIDs.empty()) {
        info.subqueryType = SubqueryPlanningType::NONE;
        auto rightPlan = planQueryGraphCollectionInNewContext(queryGraphCollection, info);
        if (leftPlan.hasUpdate()) {
            appendCrossProduct(rightPlan, leftPlan, leftPlan);
        } else {
            appendCrossProduct(leftPlan, rightPlan, leftPlan);
        }
    } else {
        // TODO(Xiyang): there is a question regarding if we want to plan as a correlated subquery
        // Multi-part query is actually CTE and CTE can be considered as a subquery but does not
        // scan from outer.
        info.subqueryType = SubqueryPlanningType::UNNEST_CORRELATED;
        info.corrExprs = joinNodeIDs;
        info.corrExprsCard = leftPlan.getCardinality();
        auto rightPlan = planQueryGraphCollectionInNewContext(queryGraphCollection, info);
        if (leftPlan.hasUpdate()) {
            appendHashJoin(joinNodeIDs, JoinType::INNER, rightPlan, leftPlan, leftPlan);
        } else {
            appendHashJoin(joinNodeIDs, JoinType::INNER, leftPlan, rightPlan, leftPlan);
        }
    }
    for (auto& predicate : predicatesToPullUp) {
        appendFilter(predicate, leftPlan);
    }
}

// The join back to the outer rows matches NULL keys, which is right for a correlated value. A
// node that the subquery matches again is different: a NULL one matches nothing.
void Planner::appendBoundNodeNotNullFilters(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& correlatedExprs, const expression_vector& filteredNodeIDs,
    LogicalPlan& innerPlan) {
    expression_set correlated{correlatedExprs.begin(), correlatedExprs.end()};
    expression_set filtered{filteredNodeIDs.begin(), filteredNodeIDs.end()};
    for (auto& node : queryGraphCollection.getQueryNodes()) {
        if (!correlated.contains(node->getInternalID()) ||
            filtered.contains(node->getInternalID())) {
            continue;
        }
        appendNotNullFilter(node->getInternalID(), innerPlan);
    }
}

static CorrelatedClause getCorrelatedClause(SubqueryType subqueryType) {
    switch (subqueryType) {
    case SubqueryType::EXISTS:
        return CorrelatedClause::EXISTS;
    case SubqueryType::COUNT:
        return CorrelatedClause::COUNT;
    }
    UNREACHABLE_CODE;
}

void Planner::planSubquery(const std::shared_ptr<Expression>& expression, LogicalPlan& outerPlan) {
    DASSERT(expression->expressionType == ExpressionType::SUBQUERY);
    auto subquery = expression->ptrCast<SubqueryExpression>();
    auto correlatedExprs = getDependentExprs(expression, *outerPlan.getSchema());
    auto predicates = subquery->getPredicatesSplitOnAnd();
    if (correlatedExprs.empty()) {
        // Plan uncorrelated subquery
        auto info = QueryGraphPlanningInfo();
        info.hint = subquery->getHint();
        info.subqueryType = SubqueryPlanningType::NONE;
        info.predicates = predicates;
        auto innerPlan =
            planQueryGraphCollectionInNewContext(*subquery->getQueryGraphCollection(), info);
        expression_vector emptyHashKeys;
        auto projectExprs = expression_vector{subquery->getProjectionExpr()};
        switch (subquery->getSubqueryType()) {
        case common::SubqueryType::EXISTS: {
            auto aggregates = expression_vector{subquery->getCountStarExpr()};
            appendAggregate(emptyHashKeys, aggregates, innerPlan);
            appendProjection(projectExprs, innerPlan);
        } break;
        case common::SubqueryType::COUNT: {
            appendAggregate(emptyHashKeys, projectExprs, innerPlan);
        } break;
        default:
            UNREACHABLE_CODE;
        }
        appendUncorrelatedLegJoin(AccumulateType::REGULAR, nullptr /* mark */, innerPlan,
            outerPlan);
        return;
    }
    const auto clause = getCorrelatedClause(subquery->getSubqueryType());
    auto decision = CorrelatedOptionalLegDecision::forClause(clause, false /* isMergeCheck */,
        subquery->getHint() != nullptr);
    auto leg = planCorrelatedLeg(decision, *subquery->getQueryGraphCollection(), predicates,
        correlatedExprs, subquery->getHint(), outerPlan);
    if (clause == CorrelatedClause::COUNT) {
        expression_vector hashKeys;
        for (auto& joinCondition : leg.joinConditions) {
            hashKeys.push_back(joinCondition.second);
        }
        appendAggregate(hashKeys, expression_vector{subquery->getProjectionExpr()}, leg.innerPlan);
    }
    // The mark of an EXISTS join is the subquery expression itself.
    auto mark = clause == CorrelatedClause::EXISTS ? expression : nullptr;
    appendCorrelatedLegJoin(leg, std::move(mark), outerPlan);
}

// Skips the subexpressions in scope: an earlier projection evaluated them, with their subqueries.
class UnplannedSubqueryCollector final : public ExpressionVisitor {
public:
    explicit UnplannedSubqueryCollector(const Schema& schema) : schema{schema} {}

    expression_vector getSubqueryExprs() const { return exprs; }

protected:
    void visitChildren(const Expression& expr) override {
        if (!schema.isExpressionInScope(expr)) {
            ExpressionVisitor::visitChildren(expr);
        }
    }
    void visitSubqueryExpr(std::shared_ptr<Expression> expr) override {
        exprs.push_back(std::move(expr));
    }

private:
    const Schema& schema;
    expression_vector exprs;
};

void Planner::planSubqueryIfNecessary(std::shared_ptr<Expression> expression, LogicalPlan& plan) {
    auto collector = UnplannedSubqueryCollector(*plan.getSchema());
    collector.visit(expression);
    for (auto& expr : collector.getSubqueryExprs()) {
        if (plan.getSchema()->isExpressionInScope(*expr)) {
            continue;
        }
        planSubquery(expr, plan);
    }
}

} // namespace planner
} // namespace lbug
