#pragma once

#include "planner/operator/logical_plan.h"

namespace lbug {
namespace main {
class ClientContext;
}
namespace binder {
class PropertyExpression;
} // namespace binder
namespace planner {
class CardinalityEstimator;
class LogicalScanNodeTable;
} // namespace planner
namespace storage {
class Index;
} // namespace storage
namespace optimizer {

struct PrimaryKeyRangePredicate {
    std::shared_ptr<binder::Expression> lowerBound;
    std::shared_ptr<binder::Expression> upperBound;
    bool lowerInclusive = true;
    bool upperInclusive = true;

    bool hasBound() const { return lowerBound != nullptr || upperBound != nullptr; }
};

struct PredicateSet {
    binder::expression_vector equalityPredicates;
    binder::expression_vector nonEqualityPredicates;

    PredicateSet() = default;
    EXPLICIT_COPY_DEFAULT_MOVE(PredicateSet);

    bool isEmpty() const { return equalityPredicates.empty() && nonEqualityPredicates.empty(); }
    void clear() {
        equalityPredicates.clear();
        nonEqualityPredicates.clear();
    }

    void addPredicate(std::shared_ptr<binder::Expression> predicate);
    std::shared_ptr<binder::Expression> popNodePKEqualityComparison(
        const binder::Expression& nodeID, common::table_id_t tableID);
    PrimaryKeyRangePredicate popNodePKRangeComparison(const binder::Expression& nodeID,
        common::table_id_t tableID);
    binder::expression_vector getAllPredicates();

private:
    PredicateSet(const PredicateSet& other)
        : equalityPredicates{other.equalityPredicates},
          nonEqualityPredicates{other.nonEqualityPredicates} {}
};

class FilterPushDownOptimizer {
public:
    explicit FilterPushDownOptimizer(main::ClientContext* context,
        const planner::CardinalityEstimator* cardinalityEstimator)
        : context{context}, cardinalityEstimator{cardinalityEstimator} {
        predicateSet = PredicateSet();
    }
    explicit FilterPushDownOptimizer(main::ClientContext* context,
        const planner::CardinalityEstimator* cardinalityEstimator, PredicateSet predicateSet)
        : predicateSet{std::move(predicateSet)}, context{context},
          cardinalityEstimator{cardinalityEstimator} {}

    void rewrite(planner::LogicalPlan* plan);

private:
    std::shared_ptr<planner::LogicalOperator> visitOperator(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Collect predicates in FILTER
    std::shared_ptr<planner::LogicalOperator> visitFilterReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Push evaluable non-throwing predicates through unary pass-through operators
    // (PROJECTION, NODE_LABEL_FILTER, REGULAR ACCUMULATE, unbounded ORDER_BY, ...).
    std::shared_ptr<planner::LogicalOperator> visitUnaryPassThroughReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Split predicates composed solely of grouping/distinct keys below AGGREGATE or DISTINCT.
    std::shared_ptr<planner::LogicalOperator> visitGroupKeySplitReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Route predicates through HASH_JOIN according to JoinType.
    std::shared_ptr<planner::LogicalOperator> visitHashJoinReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Push primary key lookup into CROSS_PRODUCT
    // E.g.
    //      Filter(a.ID=b.ID)
    //      CrossProduct                   to                  HashJoin
    //   S(a)           S(b)                            S(a)             S(b)
    std::shared_ptr<planner::LogicalOperator> visitCrossProductReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Rewrite equality predicates spanning both inputs of a non-optional CROSS_PRODUCT into an
    // INNER HASH_JOIN, applying any remaining predicates above the join.
    std::shared_ptr<planner::LogicalOperator> rewriteCrossProductJoinConditions(
        const std::shared_ptr<planner::LogicalOperator>& op, PredicateSet remainingPSet);

    // Push FILTER into SCAN_NODE_TABLE, and turn index lookup into INDEX_SCAN.
    std::shared_ptr<planner::LogicalOperator> visitScanNodeTableReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    void prunePartitions(planner::LogicalScanNodeTable& scan);
    // Push Filter into EXTEND.
    std::shared_ptr<planner::LogicalOperator> visitExtendReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);
    // Push Filter into TABLE_FUNCTION_CALL
    std::shared_ptr<planner::LogicalOperator> visitTableFunctionCallReplace(
        const std::shared_ptr<planner::LogicalOperator>& op);

    // Finish the current push down optimization by apply remaining predicates as a single filter.
    // And heuristically reorder equality predicates first in the filter.
    std::shared_ptr<planner::LogicalOperator> finishPushDown(
        std::shared_ptr<planner::LogicalOperator> op);
    std::shared_ptr<planner::LogicalOperator> appendFilters(
        const binder::expression_vector& predicates,
        std::shared_ptr<planner::LogicalOperator> child);
    std::shared_ptr<planner::LogicalOperator> appendFiltersStatsAware(
        binder::expression_vector predicates, std::shared_ptr<planner::LogicalOperator> child);

    std::shared_ptr<planner::LogicalOperator> appendFilter(
        std::shared_ptr<binder::Expression> predicate,
        std::shared_ptr<planner::LogicalOperator> child);

    std::shared_ptr<planner::LogicalOperator> visitChildren(
        const std::shared_ptr<planner::LogicalOperator>& op);

    // Whether looking up numKeys keys in an ART primary key is estimated to be cheaper than
    // scanning the table. Without statistics the index is assumed cheaper.
    bool isPrimaryKeyLookupCheaper(common::table_id_t tableID, uint64_t numKeys) const;
    // keys is the equality operand, or the key list when isKeyList; literal keys are counted in
    // the index.
    bool isSecondaryARTLookupCheaper(common::table_id_t tableID, const std::string& dbName,
        const binder::PropertyExpression& property, const std::string& indexName,
        const binder::Expression& keys, bool isKeyList) const;
    // Counts the range's entries in the ART primary-key index, up to the number at which the scan
    // becomes cheaper.
    bool isPrimaryKeyRangeLookupCheaper(common::table_id_t tableID, storage::Index& index,
        const PrimaryKeyRangePredicate& range) const;
    // numListKeys is the size of the IN list the scan would filter on, or 0 for a comparison.
    double estimateScanCost(double numRows, uint64_t numListKeys) const;
    double getNumUncommittedRows(common::table_id_t tableID) const;

private:
    PredicateSet predicateSet;
    main::ClientContext* context;
    const planner::CardinalityEstimator* cardinalityEstimator;
};

} // namespace optimizer
} // namespace lbug
