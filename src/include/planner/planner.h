#pragma once

#include "binder/bound_statement.h"
#include "binder/query/query_graph.h"
#include "common/enums/accumulate_type.h"
#include "common/enums/extend_direction.h"
#include "common/enums/join_type.h"
#include "planner/join_order/cardinality_estimator.h"
#include "planner/join_order_enumerator_context.h"
#include "planner/operator/logical_plan.h"
#include "planner/operator/sip/semi_mask_target_type.h"

namespace lbug {
namespace extension {
class PlannerExtension;
}
namespace binder {
struct BoundTableScanInfo;
struct BoundCopyFromInfo;
struct BoundInsertInfo;
struct BoundSetPropertyInfo;
struct BoundDeleteInfo;
struct BoundJoinHintNode;
class NormalizedSingleQuery;
class NormalizedQueryPart;
struct LatePropertyFetch;
class BoundReadingClause;
class BoundUpdatingClause;
class BoundProjectionBody;
} // namespace binder
namespace planner {

struct LogicalInsertInfo;

enum class SubqueryPlanningType : uint8_t {
    NONE = 0,
    UNNEST_CORRELATED = 1,
    CORRELATED = 2,
};

struct QueryGraphPlanningInfo {
    // Predicate info.
    binder::expression_vector predicates;
    // Subquery info.
    SubqueryPlanningType subqueryType = SubqueryPlanningType::NONE;
    binder::expression_vector corrExprs;
    cardinality_t corrExprsCard = 0;
    // Join hint info.
    std::shared_ptr<binder::BoundJoinHintNode> hint = nullptr;

    bool containsCorrExpr(const binder::Expression& expr) const;
};

// Clause whose correlated leg Planner::planCorrelatedLeg decorrelates.
enum class CorrelatedClause : uint8_t {
    OPTIONAL_MATCH = 0,
    EXISTS = 1,
    COUNT = 2,
};

// How to plan a correlated OPTIONAL MATCH, EXISTS or COUNT leg once predicate analysis is done.
// Computed purely from named gates (see decide()) so the branch policy is reviewable
// and unit-testable in isolation; Planner::planCorrelatedLeg only executes the chosen strategy.
struct CorrelatedOptionalLegDecision {
    CorrelatedClause clause = CorrelatedClause::OPTIONAL_MATCH;

    // Per-clause rules, set by forClause(). The defaults are OPTIONAL MATCH's; EXISTS and COUNT
    // turn all of them off, so they unnest whenever the predicate analysis succeeds.

    // An explicit join hint selects the legacy path, as a MERGE existence check does.
    bool hintSelectsLegacyPath = true;
    // Unnest only when innerSelective or hasCrossVariableJoin holds.
    bool unnestNeedsSelectivity = true;
    // A recursive rel keeps the leg correlated: path construction relies on correlated
    // execution.
    bool recursiveRelStaysCorrelated = true;
    // A leg eligible for a primary-key lookup (pkLookupEligible) is planned as one.
    bool usesPrimaryKeyLookup = true;

    // Set by forClause() for a MERGE existence check, or for an explicit join hint where
    // hintSelectsLegacyPath: legacy predicate analysis (no constant-equality routing), no
    // primary-key lookup, and unnest whenever the analysis succeeds.
    bool legacyPath = false;

    // Filled by Planner::planCorrelatedLeg from the leg's analysis.
    // Every correlated predicate is an unnestable equality.
    bool canUnnest = false;
    // Every correlated node is constant-filtered inside the leg, so the standalone
    // leg plan is selective on its own.
    bool innerSelective = false;
    // Some join condition equates different variables (e.g. an outer element ID
    // equated with a different leg-local variable's ID): correlated execution cannot
    // turn it into a scan-side semi mask, so every outer batch would re-run full leg
    // scans behind a filter.
    bool hasCrossVariableJoin = false;
    // The leg contains a recursive pattern.
    bool hasRecursiveRel = false;
    // A single node matched by primary key against outer expressions: probe the PK
    // index per outer binding. Eligibility requires the key to depend on outer
    // expressions (a constant key never qualifies), so this strategy cannot steal
    // legs the unnest branch would serve better.
    bool pkLookupEligible = false;

    // UNNEST_LEFT_JOIN plans the leg on its own and joins it on the analyzed join conditions
    // (a LEFT join for OPTIONAL MATCH, a MARK join for EXISTS, a COUNT join for COUNT).
    enum class Strategy { PRIMARY_KEY_LOOKUP, UNNEST_LEFT_JOIN, CORRELATED };

    static CorrelatedOptionalLegDecision forClause(CorrelatedClause clause, bool isMergeCheck,
        bool hasHint);

    Strategy decide() const {
        if (usesPrimaryKeyLookup && !legacyPath && !hasRecursiveRel && pkLookupEligible) {
            return Strategy::PRIMARY_KEY_LOOKUP;
        }
        if (!canUnnest) {
            return Strategy::CORRELATED;
        }
        if (legacyPath) {
            return Strategy::UNNEST_LEFT_JOIN;
        }
        const auto selective = !unnestNeedsSelectivity || innerSelective || hasCrossVariableJoin;
        const auto recursiveVeto = recursiveRelStaysCorrelated && hasRecursiveRel;
        return selective && !recursiveVeto ? Strategy::UNNEST_LEFT_JOIN : Strategy::CORRELATED;
    }
};

// Inner side of a correlated leg, built by Planner::planCorrelatedLeg.
struct CorrelatedLegPlan {
    // The decision with the leg's analysis inputs filled in.
    CorrelatedOptionalLegDecision decision;
    LogicalPlan innerPlan;
    std::vector<binder::expression_pair> joinConditions;
    SubqueryPlanningType planningType = SubqueryPlanningType::NONE;
};

// True when an operator only passes through, filters, or combines already-bound rows,
// so it cannot introduce null bindings (used by the collect-membership rewrite's
// null-supply check). Every
// LogicalOperatorType enumerator is listed explicitly with no default label, so
// -Wswitch turns an unclassified new operator into a build failure (see #935)
// instead of a silent behavior change; unlisted-in-spirit newcomers must be added to
// one of the two arms below. Declared here so the classification table is unit-testable.
bool isNullFreeOperator(LogicalOperatorType type);

// Group property expressions based on node/relationship.
class PropertyExprCollection {
public:
    void addProperties(const std::string& patternName,
        std::shared_ptr<binder::Expression> property);
    binder::expression_vector getProperties(const binder::Expression& pattern) const;
    binder::expression_vector getProperties() const;

    void clear();

private:
    std::unordered_map<std::string, binder::expression_vector> patternNameToProperties;
};

class LBUG_API Planner {
public:
    explicit Planner(main::ClientContext* clientContext);
    DELETE_COPY_AND_MOVE(Planner);

    LogicalPlan planStatement(const binder::BoundStatement& statement);

    // Plan simple statement.
    LogicalPlan planCreateTable(const binder::BoundStatement& statement);
    LogicalPlan planCreateIndex(const binder::BoundStatement& statement);
    LogicalPlan planCreateConstraint(const binder::BoundStatement& statement);
    LogicalPlan planDropConstraint(const binder::BoundStatement& statement);
    LogicalPlan planCreateType(const binder::BoundStatement& statement);
    LogicalPlan planCreateSequence(const binder::BoundStatement& statement);
    LogicalPlan planCreateMacro(const binder::BoundStatement& statement);
    LogicalPlan planDrop(const binder::BoundStatement& statement);
    LogicalPlan planAlter(const binder::BoundStatement& statement);
    LogicalPlan planAnalyze(const binder::BoundStatement& statement);
    LogicalPlan planStandaloneCall(const binder::BoundStatement& statement);
    LogicalPlan planStandaloneCallFunction(const binder::BoundStatement& statement);
    LogicalPlan planExplain(const binder::BoundStatement& statement);
    LogicalPlan planTransaction(const binder::BoundStatement& statement);
    LogicalPlan planExtension(const binder::BoundStatement& statement);
    LogicalPlan planAttachDatabase(const binder::BoundStatement& statement);
    LogicalPlan planDetachDatabase(const binder::BoundStatement& statement);
    LogicalPlan planUseDatabase(const binder::BoundStatement& statement);
    LogicalPlan planCreateGraph(const binder::BoundStatement& statement);
    LogicalPlan planUseGraph(const binder::BoundStatement& statement);
    LogicalPlan planExtensionClause(const binder::BoundStatement& statement);

    // Plan copy.
    LogicalPlan planCopyTo(const binder::BoundStatement& statement);
    LogicalPlan planCopyFrom(const binder::BoundStatement& statement);
    LogicalPlan planCopyNodeFrom(const binder::BoundCopyFromInfo* info);
    LogicalPlan planCopyRelFrom(const binder::BoundCopyFromInfo* info);

    // Plan export/import database
    std::vector<std::shared_ptr<LogicalOperator>> planExportTableData(
        const binder::BoundStatement& boundExportDatabase);
    LogicalPlan planExportDatabase(const binder::BoundStatement& statement);
    LogicalPlan planImportDatabase(const binder::BoundStatement& statement);

    // Plan query.
    LogicalPlan planQuery(const binder::BoundStatement& boundStatement);
    LogicalPlan planSingleQuery(const binder::NormalizedSingleQuery& singleQuery);
    void planQueryPart(const binder::NormalizedQueryPart& queryPart, bool limitFollows,
        LogicalPlan& prevPlan);
    void planLatePropertyFetch(const binder::LatePropertyFetch& fetch, LogicalPlan& plan);

    // Plan read.
    void planReadingClause(const binder::BoundReadingClause& readingClause, LogicalPlan& plan);
    void planMatchClause(const binder::BoundReadingClause& readingClause, LogicalPlan& plan);
    void planUnwindClause(const binder::BoundReadingClause& readingClause, LogicalPlan& plan);
    void planTableFunctionCall(const binder::BoundReadingClause& readingClause, LogicalPlan& plan);

    void planReadOp(std::shared_ptr<LogicalOperator> op,
        const binder::expression_vector& predicates, LogicalPlan& plan);
    void planLoadFrom(const binder::BoundReadingClause& readingClause, LogicalPlan& plan);

    // Plan updating
    void planUpdatingClause(const binder::BoundUpdatingClause& updatingClause, LogicalPlan& plan);
    void planInsertClause(const binder::BoundUpdatingClause& updatingClause, LogicalPlan& plan);
    void planMergeClause(const binder::BoundUpdatingClause& updatingClause, LogicalPlan& plan);
    void planSetClause(const binder::BoundUpdatingClause& updatingClause, LogicalPlan& plan);
    void planDeleteClause(const binder::BoundUpdatingClause& updatingClause, LogicalPlan& plan);

    // Plan projection
    void planProjectionBody(const binder::BoundProjectionBody* projectionBody, LogicalPlan& plan);
    void planProjectionBody(const binder::BoundProjectionBody* projectionBody,
        const std::vector<binder::LatePropertyFetch>& postLimitLateFetches, LogicalPlan& plan);
    void planAggregate(const binder::expression_vector& expressionsToAggregate,
        const binder::expression_vector& expressionsToGroupBy, LogicalPlan& plan);
    void planOrderBy(const binder::expression_vector& expressionsToProject,
        const binder::expression_vector& expressionsToOrderBy, const std::vector<bool>& isAscOrders,
        LogicalPlan& plan);

    // Plan subquery
    // A MERGE existence check passes a mark, which the join sets to whether the leg matched. A
    // matched flag (BoundMatchClause::getMatchedFlag) is TRUE on the leg's rows, so the join
    // leaves it NULL on the outer rows the leg does not match.
    void planOptionalMatch(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, std::shared_ptr<binder::Expression> mark,
        std::shared_ptr<binder::Expression> matchedFlag, LogicalPlan& leftPlan,
        std::shared_ptr<binder::BoundJoinHintNode> hint);
    void appendMatchedFlag(const std::shared_ptr<binder::Expression>& matchedFlag,
        LogicalPlan& plan);
    void planRegularMatch(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, LogicalPlan& leftPlan,
        std::shared_ptr<binder::BoundJoinHintNode> hint);
    void planSubquery(const std::shared_ptr<binder::Expression>& subquery, LogicalPlan& outerPlan);
    void appendBoundNodeNotNullFilters(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& correlatedExprs, LogicalPlan& innerPlan);
    void planSubqueryIfNecessary(std::shared_ptr<binder::Expression> expression, LogicalPlan& plan);
    // A node that an UNWIND took out of a list, and the variable of the list element.
    struct UnwoundNode {
        std::shared_ptr<binder::NodeExpression> node;
        std::shared_ptr<binder::Expression> element;
    };
    void appendUnwoundNodeProperties(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& clauseExpressions, bool onlyRead, LogicalPlan& plan);
    void appendUnwoundNodeProperties(const UnwoundNode& unwound, const binder::expression_set& read,
        bool onlyRead, LogicalPlan& plan);
    bool tryAppendElementProperties(const UnwoundNode& unwound,
        const binder::expression_vector& properties, LogicalPlan& plan);
    // Decorrelates a leg with correlated expressions: computes the decision's analysis inputs
    // from the leg, plans the inner side of the strategy it decides and, for the replay shape
    // (CORRELATED), appends the ACCUMULATE that feeds the replay to outerPlan. The returned leg
    // carries the filled decision.
    CorrelatedLegPlan planCorrelatedLeg(CorrelatedOptionalLegDecision decision,
        const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates,
        const binder::expression_vector& correlatedExprs,
        std::shared_ptr<binder::BoundJoinHintNode> hint, LogicalPlan& outerPlan);
    // Joins a correlated leg to outerPlan with the join type of the leg's clause. The replay
    // shape joins with NULL-safe keys. When outerPlan writes, the inner side runs after it.
    void appendCorrelatedLegJoin(CorrelatedLegPlan& leg, std::shared_ptr<binder::Expression> mark,
        LogicalPlan& outerPlan);
    // Joins a leg without correlated expressions to outerPlan as a cross product with the given
    // accumulate type. When outerPlan writes, the inner side runs after it.
    void appendUncorrelatedLegJoin(common::AccumulateType accumulateType,
        std::shared_ptr<binder::Expression> mark, const LogicalPlan& innerPlan,
        LogicalPlan& outerPlan);

    static binder::expression_vector getCorrelatedExprs(
        const binder::QueryGraphCollection& collection, const binder::expression_vector& predicates,
        Schema* outerSchema);

    // Plan query graphs
    LogicalPlan planQueryGraphCollectionInNewContext(
        const binder::QueryGraphCollection& queryGraphCollection,
        const QueryGraphPlanningInfo& info);
    LogicalPlan planQueryGraphCollection(const binder::QueryGraphCollection& queryGraphCollection,
        const QueryGraphPlanningInfo& info);
    LogicalPlan planQueryGraph(const binder::QueryGraph& queryGraph,
        const QueryGraphPlanningInfo& info);

    // Plan node/rel table scan
    void planBaseTableScans(const QueryGraphPlanningInfo& info);
    void planCorrelatedExpressionsScan(const QueryGraphPlanningInfo& info);
    void planNodeScan(uint32_t nodePos);
    void planNodeIDScan(uint32_t nodePos);
    void planRelScan(uint32_t relPos, const QueryGraphPlanningInfo& info);
    void appendExtend(std::shared_ptr<binder::NodeExpression> boundNode,
        std::shared_ptr<binder::NodeExpression> nbrNode, std::shared_ptr<binder::RelExpression> rel,
        common::ExtendDirection direction, const binder::expression_vector& properties,
        LogicalPlan& plan);

    // Plan dp level
    void planLevel(uint32_t level);
    void planLevelExactly(uint32_t level);
    void planLevelApproximately(uint32_t level);

    // Plan worst case optimal join
    void planWCOJoin(uint32_t leftLevel, uint32_t rightLevel);
    void planWCOJoin(const binder::SubqueryGraph& subgraph,
        const std::vector<std::shared_ptr<binder::RelExpression>>& rels,
        const std::shared_ptr<binder::NodeExpression>& intersectNode);

    // Plan index-nested-loop join / hash join
    void planInnerJoin(uint32_t leftLevel, uint32_t rightLevel);
    bool tryPlanINLJoin(const binder::SubqueryGraph& subgraph,
        const binder::SubqueryGraph& otherSubgraph,
        const std::vector<std::shared_ptr<binder::NodeExpression>>& joinNodes);
    bool tryPlanPackedINLJoin(const binder::SubqueryGraph& subgraph,
        const binder::SubqueryGraph& otherSubgraph,
        const std::vector<std::shared_ptr<binder::NodeExpression>>& joinNodes);
    // Lookup join: when one side of an inner equi-join on a single node ID is a bare
    // single-node table scan of that node (pure payload fetch, e.g. Q1's Person scan) and the
    // other side already binds the node ID with a small estimated cardinality, add a
    // per-tuple primary-key lookup plan (inner semantics) alongside the hash join
    // candidates. The lookup participates in cost competition like every other plan:
    // it is only added when cheaper than the current max cost, and the cheapest plan
    // wins, so hash alternatives are never pruned.
    // Returns true when a lookup plan was added.
    bool tryPlanLookupJoin(const binder::SubqueryGraph& innerSubgraph, const LogicalPlan& innerPlan,
        const LogicalPlan& outerPlan, const std::shared_ptr<binder::NodeExpression>& joinNode,
        const binder::expression_vector& predicates, const binder::SubqueryGraph& newSubgraph,
        uint64_t maxCost);
    void planInnerHashJoin(const binder::SubqueryGraph& subgraph,
        const binder::SubqueryGraph& otherSubgraph,
        const std::vector<std::shared_ptr<binder::NodeExpression>>& joinNodes, bool flipPlan);

    // Plan semi mask
    void appendNodeSemiMask(SemiMaskTargetType targetType, const binder::NodeExpression& node,
        LogicalPlan& plan);
    LogicalPlan getNodeSemiMaskPlan(SemiMaskTargetType targetType,
        const binder::NodeExpression& node, std::shared_ptr<binder::Expression> nodePredicate);

    // This is mostly used when we try to reinterpret function output as node and read its
    // properties, e.g. query_vector_index, gds algorithms ...
    LogicalPlan getNodePropertyScanPlan(const binder::NodeExpression& node);

    // Append dummy sink
    void appendDummySink(LogicalPlan& plan);

    // Append empty result
    void appendEmptyResult(LogicalPlan& plan);

    // Append updating operators
    void appendInsertNode(const std::vector<const binder::BoundInsertInfo*>& boundInsertInfos,
        LogicalPlan& plan);
    void appendInsertRel(const std::vector<const binder::BoundInsertInfo*>& boundInsertInfos,
        LogicalPlan& plan);

    void appendSetProperty(const std::vector<binder::BoundSetPropertyInfo>& infos,
        LogicalPlan& plan);
    void appendDelete(const std::vector<binder::BoundDeleteInfo>& infos, LogicalPlan& plan);
    std::unique_ptr<LogicalInsertInfo> createLogicalInsertInfo(
        const binder::BoundInsertInfo* info) const;

    // Append projection operators
    void appendProjection(const binder::expression_vector& expressionsToProject, LogicalPlan& plan);
    void appendAggregate(const binder::expression_vector& expressionsToGroupBy,
        const binder::expression_vector& expressionsToAggregate, LogicalPlan& plan);
    void appendOrderBy(const binder::expression_vector& expressions,
        const std::vector<bool>& isAscOrders, LogicalPlan& plan);
    void appendMultiplicityReducer(LogicalPlan& plan);
    void appendLimit(std::shared_ptr<binder::Expression> skipNum,
        std::shared_ptr<binder::Expression> limitNum, LogicalPlan& plan);

    // Append scan operators
    void appendExpressionsScan(const binder::expression_vector& expressions, LogicalPlan& plan);
    void appendScanNodeTable(std::shared_ptr<binder::Expression> nodeID,
        std::vector<common::table_id_t> tableIDs, const binder::expression_vector& properties,
        LogicalPlan& plan, const binder::NodeOrRelExpression* nodeOrRel = nullptr);
    // Whether the node has exactly one table, a native node table with a primary-key index.
    bool hasUsablePrimaryKeyIndex(const binder::NodeExpression& node) const;
    bool tryPlanQueryPrimaryKeyLookup(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, LogicalPlan& plan);
    void appendQueryPrimaryKeyLookup(const binder::NodeExpression& node, common::table_id_t tableID,
        std::shared_ptr<binder::Expression> key, LogicalPlan& plan);
    bool tryPlanCorrelatedPrimaryKeyLookup(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, const binder::expression_vector& corrExprs,
        const Schema& outerSchema, common::cardinality_t corrExprsCard, LogicalPlan& rightPlan);
    // Pure eligibility half of tryPlanCorrelatedPrimaryKeyLookup (no plan mutation):
    // single node, single table with a PK index, and an equality of the node's PK
    // against an expression computable from the correlated bindings. On success fills
    // the usable key and the remaining (residual) predicates. Safe to call
    // speculatively from the branch decision (see CorrelatedOptionalLegDecision).
    bool findCorrelatedPrimaryKeyLookupKey(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, const binder::expression_vector& corrExprs,
        const Schema& outerSchema, std::shared_ptr<binder::Expression>& key,
        binder::expression_vector& residualPredicates) const;
    // Unnest an IN-membership test over an outer COLLECT-built node list: WITH k,
    // COLLECT(x) AS C ... OPTIONAL MATCH ... WHERE y IN C becomes (group key, element)
    // rows plus y = x, so the membership test hash-joins instead of scanning a list
    // per row. Rewrites predicates in place; extends leftPlan with UNWIND + DISTINCT.
    // Returns false (leaving everything untouched) unless the shape provably preserves
    // semantics. See plan_collect_membership.cpp for the conditions.
    bool tryUnnestCollectMembership(const binder::QueryGraphCollection& queryGraphCollection,
        binder::expression_vector& predicates, LogicalPlan& leftPlan);
    // Property collect-membership unnest with PK-seeded chain (Q12): rewrites
    // `node.Prop IN COLLECT(node.Prop)` + plans the leg as a PK-seeded chain with an
    // anchor meet (see plan_seeded_chain.cpp). Consumes the whole leg on success.
    bool tryPlanPropertySeededChain(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, LogicalPlan& leftPlan);
    // Scalar-seeded chain for correlated PK equalities (Q6): plans a leg with
    // `node.Prop = <outer scalar>` (node PK) as a PK-seeded chain decorrelated via
    // ACCUMULATE + EXPRESSIONS_SCAN (see plan_seeded_chain.cpp). Consumes the whole leg.
    bool tryPlanScalarSeededChain(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, LogicalPlan& leftPlan);
    // Scans the node's properties that are not in the plan yet and joins them on the node ID.
    // Returns false, appending nothing, when every property is already in scope.
    bool appendMissingNodeProperties(const binder::NodeExpression& node, LogicalPlan& plan);
    // Bound expand: single-hop regular MATCH with exactly one bound endpoint as a
    // correlated index-nested-loop over CSR instead of scan + hash join. Shares the
    // lookup-join guards (small flat trusted outer, same cardinality cap) so the two
    // INLJ paths do not diverge; see plan_bound_expand.cpp for conditions.
    bool tryPlanBoundExpand(const binder::QueryGraphCollection& queryGraphCollection,
        const binder::expression_vector& predicates, LogicalPlan& leftPlan);
    // Staged distinct pre-aggregation over LEFT-join chains: AGGREGATE(keys=K, all COUNT
    // DISTINCT) over a left-deep LEFT-only chain becomes per-stage aggregates grouping
    // by K plus payloads (see plan_distinct_pre_aggregate.cpp). Runs at appendAggregate time;
    // returns true when the plan was rewritten (caller appends nothing).
    bool tryPreAggregateDistinctLeftChain(const binder::expression_vector& keys,
        const binder::expression_vector& aggregates, LogicalPlan& plan);

    // Append extend operators
    void appendNonRecursiveExtend(const std::shared_ptr<binder::NodeExpression>& boundNode,
        const std::shared_ptr<binder::NodeExpression>& nbrNode,
        const std::shared_ptr<binder::RelExpression>& rel, common::ExtendDirection direction,
        bool extendFromSource, const binder::expression_vector& properties, LogicalPlan& plan);
    void appendPackedExtend(const std::shared_ptr<binder::NodeExpression>& boundNode,
        const std::shared_ptr<binder::NodeExpression>& nbrNode,
        const std::shared_ptr<binder::RelExpression>& rel, common::ExtendDirection direction,
        bool extendFromSource, const binder::expression_vector& properties, LogicalPlan& plan);
    void appendRecursiveExtend(const std::shared_ptr<binder::NodeExpression>& boundNode,
        const std::shared_ptr<binder::NodeExpression>& nbrNode,
        const std::shared_ptr<binder::RelExpression>& rel, common::ExtendDirection direction,
        LogicalPlan& plan);
    void createPathNodePropertyScanPlan(const std::shared_ptr<binder::NodeExpression>& node,
        const binder::expression_vector& properties, LogicalPlan& plan);
    void createPathRelPropertyScanPlan(const std::shared_ptr<binder::NodeExpression>& boundNode,
        const std::shared_ptr<binder::NodeExpression>& nbrNode,
        const std::shared_ptr<binder::RelExpression>& recursiveRel,
        common::ExtendDirection direction, bool extendFromSource,
        const binder::expression_vector& properties, LogicalPlan& plan);
    void appendNodeLabelFilter(std::shared_ptr<binder::Expression> nodeID,
        std::unordered_set<common::table_id_t> tableIDSet, LogicalPlan& plan);

    // Append Join operators
    void appendHashJoin(const binder::expression_vector& joinNodeIDs, common::JoinType joinType,
        LogicalPlan& probePlan, LogicalPlan& buildPlan, LogicalPlan& resultPlan);
    void appendHashJoin(const binder::expression_vector& joinNodeIDs, common::JoinType joinType,
        std::shared_ptr<binder::Expression> mark, LogicalPlan& probePlan, LogicalPlan& buildPlan,
        LogicalPlan& resultPlan);
    void appendHashJoin(const std::vector<binder::expression_pair>& joinConditions,
        common::JoinType joinType, std::shared_ptr<binder::Expression> mark, LogicalPlan& probePlan,
        LogicalPlan& buildPlan, LogicalPlan& resultPlan);
    void appendMarkJoin(const binder::expression_vector& joinNodeIDs,
        const std::shared_ptr<binder::Expression>& mark, LogicalPlan& probePlan,
        LogicalPlan& buildPlan, LogicalPlan& resultPlan);
    void appendMarkJoin(const std::vector<binder::expression_pair>& joinConditions,
        const std::shared_ptr<binder::Expression>& mark, LogicalPlan& probePlan,
        LogicalPlan& buildPlan, LogicalPlan& resultPlan);
    void appendIntersect(const std::shared_ptr<binder::Expression>& intersectNodeID,
        binder::expression_vector& boundNodeIDs, LogicalPlan& probePlan,
        std::vector<LogicalPlan>& buildPlans);

    void appendCrossProduct(const LogicalPlan& probePlan, const LogicalPlan& buildPlan,
        LogicalPlan& resultPlan);
    // Optional cross product produce at least one tuple for each probe tuple
    void appendOptionalCrossProduct(std::shared_ptr<binder::Expression> mark,
        const LogicalPlan& probePlan, const LogicalPlan& buildPlan, LogicalPlan& resultPlan);
    // Cross product whose build side runs after the probe side, so it reads the probe's writes.
    void appendAccCrossProduct(common::AccumulateType accumulateType,
        std::shared_ptr<binder::Expression> mark, LogicalPlan& probePlan,
        const LogicalPlan& buildPlan, LogicalPlan& resultPlan);
    void appendCrossProduct(common::AccumulateType accumulateType,
        std::shared_ptr<binder::Expression> mark, const LogicalPlan& probePlan,
        const LogicalPlan& buildPlan, LogicalPlan& resultPlan);

    // Append accumulate operators
    // Skip if plan has been accumulated.
    void tryAppendAccumulate(LogicalPlan& plan);
    // Accumulate everything.
    void appendAccumulate(LogicalPlan& plan);
    // Accumulate everything. Append mark.
    void appendOptionalAccumulate(std::shared_ptr<binder::Expression> mark, LogicalPlan& plan);
    // Append accumulate with a set of expressions being flattened first.
    void appendAccumulate(const binder::expression_vector& flatExprs, LogicalPlan& plan);
    // Append accumulate with a set of expressions being flattened first. Append mark.
    void appendAccumulate(common::AccumulateType accumulateType,
        const binder::expression_vector& flatExprs, std::shared_ptr<binder::Expression> mark,
        LogicalPlan& plan);

    void appendDummyScan(LogicalPlan& plan);

    void appendUnwind(const binder::BoundReadingClause& boundReadingClause, LogicalPlan& plan);

    void appendFlattens(const f_group_pos_set& groupsPos, LogicalPlan& plan);
    void appendFlattenIfNecessary(f_group_pos groupPos, LogicalPlan& plan);

    void appendFilters(const binder::expression_vector& predicates, LogicalPlan& plan);
    void appendFilter(const std::shared_ptr<binder::Expression>& predicate, LogicalPlan& plan);
    void appendNotNullFilter(const std::shared_ptr<binder::Expression>& expression,
        LogicalPlan& plan);

    void appendTableFunctionCall(const binder::BoundTableScanInfo& info, LogicalPlan& plan);

    void appendDistinct(const binder::expression_vector& keys, LogicalPlan& plan);

    const CardinalityEstimator& getCardinalityEstimator() const { return cardinalityEstimator; }
    CardinalityEstimator& getCardinliatyEstimatorUnsafe() { return cardinalityEstimator; }

    // Get operators
    static std::shared_ptr<LogicalOperator> getTableFunctionCall(
        const binder::BoundTableScanInfo& info);
    static std::shared_ptr<LogicalOperator> getTableFunctionCall(
        const binder::BoundReadingClause& readingClause);

    LogicalPlan createUnionPlan(std::vector<LogicalPlan>& childrenPlans,
        const binder::expression_vector& expressions,
        const std::vector<binder::expression_vector>& childProjections, bool isUnionAll);

    binder::expression_vector getProperties(const binder::Expression& pattern) const;

    JoinOrderEnumeratorContext enterNewContext();
    void exitContext(JoinOrderEnumeratorContext prevContext);
    PropertyExprCollection enterNewPropertyExprCollection();
    void exitPropertyExprCollection(PropertyExprCollection collection);

    static binder::expression_vector getNewlyMatchedExprs(
        const std::vector<binder::SubqueryGraph>& prevs, const binder::SubqueryGraph& new_,
        const binder::expression_vector& exprs);
    static binder::expression_vector getNewlyMatchedExprs(const binder::SubqueryGraph& prev,
        const binder::SubqueryGraph& new_, const binder::expression_vector& exprs);
    static binder::expression_vector getNewlyMatchedExprs(const binder::SubqueryGraph& leftPrev,
        const binder::SubqueryGraph& rightPrev, const binder::SubqueryGraph& new_,
        const binder::expression_vector& exprs);

private:
    main::ClientContext* clientContext;
    PropertyExprCollection propertyExprCollection;
    std::vector<UnwoundNode> unwoundNodes;
    // Whether a clause of this single query planned so far writes. A leg's own plan does not show
    // the outer writes.
    bool hasPlannedUpdate = false;
    CardinalityEstimator cardinalityEstimator;
    JoinOrderEnumeratorContext context;
    const QueryGraphPlanningInfo* currentQueryGraphPlanningInfo = nullptr;
    std::vector<extension::PlannerExtension*> plannerExtensions;
};

} // namespace planner
} // namespace lbug
