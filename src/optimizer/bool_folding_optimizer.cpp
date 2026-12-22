#include "optimizer/bool_folding_optimizer.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "binder/expression/case_expression.h"
#include "binder/expression/lambda_expression.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/node_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/rel_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/expression/subquery_expression.h"
#include "binder/expression_visitor.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/constants.h"
#include "common/enums/expression_type.h"
#include "common/types/value/value.h"
#include "function/arithmetic/vector_arithmetic_functions.h"
#include "function/boolean/vector_boolean_functions.h"
#include "function/scalar_function.h"
#include "planner/operator/extend/logical_recursive_extend.h"
#include "planner/operator/logical_accumulate.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_cross_product.h"
#include "planner/operator/logical_distinct.h"
#include "planner/operator/logical_empty_result.h"
#include "planner/operator/logical_filter.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_limit.h"
#include "planner/operator/logical_order_by.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/logical_unwind.h"
#include "planner/operator/operator_properties.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"

using namespace lbug::binder;
using namespace lbug::common;
using namespace lbug::planner;
using namespace lbug::function;

namespace lbug {
namespace optimizer {

namespace {

// ---------------------------------------------------------------------------
// Helpers: side-effect and state-mutation checks
// ---------------------------------------------------------------------------

bool hasStateMutatingVolatile(const Expression& expr) {
    if (expr.expressionType == ExpressionType::LAMBDA) {
        auto body = expr.constCast<LambdaExpression>().getFunctionExpr();
        if (body != nullptr && hasStateMutatingVolatile(*body)) {
            return true;
        }
    }
    if (expr.expressionType == ExpressionType::FUNCTION) {
        const auto& func = expr.constCast<ScalarFunctionExpression>().getFunction();
        if (!func.isReadOnly || func.name == SetSeedFunction::name) {
            return true;
        }
    }
    for (auto& child : ExpressionChildrenCollector::collectChildren(expr)) {
        if (hasStateMutatingVolatile(*child)) {
            return true;
        }
    }
    return false;
}

#pragma push_macro("DELETE")
#undef DELETE

bool operatorHasExpr(const LogicalOperator& op, bool (*matches)(const Expression&)) {
    auto anyMatches = [matches](const expression_vector& exprs) {
        for (const auto& expr : exprs) {
            if (expr != nullptr && matches(*expr)) {
                return true;
            }
        }
        return false;
    };
    // Exhaustive over LogicalOperatorType (no default: label).
    switch (op.getOperatorType()) {
    case LogicalOperatorType::FILTER:
        return matches(*op.constCast<LogicalFilter>().getPredicate());
    case LogicalOperatorType::PROJECTION:
        return anyMatches(op.constCast<LogicalProjection>().getExpressionsToProject());
    case LogicalOperatorType::DISTINCT:
        return anyMatches(op.constCast<LogicalDistinct>().getKeys());
    case LogicalOperatorType::ORDER_BY: {
        const auto& orderBy = op.constCast<LogicalOrderBy>();
        return anyMatches(orderBy.getExpressionsToOrderBy()) ||
               (orderBy.hasSkipNum() && matches(*orderBy.getSkipNum())) ||
               (orderBy.hasLimitNum() && matches(*orderBy.getLimitNum()));
    }
    case LogicalOperatorType::LIMIT: {
        const auto& limit = op.constCast<LogicalLimit>();
        return (limit.hasSkipNum() && matches(*limit.getSkipNum())) ||
               (limit.hasLimitNum() && matches(*limit.getLimitNum()));
    }
    case LogicalOperatorType::UNWIND:
        return matches(*op.constCast<LogicalUnwind>().getInExpr());
    case LogicalOperatorType::AGGREGATE: {
        const auto& agg = op.constCast<LogicalAggregate>();
        return anyMatches(agg.getAllKeys()) || anyMatches(agg.getAggregates());
    }
    case LogicalOperatorType::RECURSIVE_EXTEND: {
        // A node predicate is planned as a child of this operator, which the caller visits.
        const auto& bindData = op.constCast<LogicalRecursiveExtend>().getBindData();
        for (const auto& info : bindData.graphEntry.relInfos) {
            if (info.predicate != nullptr && matches(*info.predicate)) {
                return true;
            }
        }
        return false;
    }
    case LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP:
        return matches(*op.constCast<LogicalQueryPrimaryKeyLookup>().getKey());
    // Pure operators that do not evaluate new scalar expressions of their own, plus non-PURE
    // write/DDL/IO operators (already caught by SideEffectClass != PURE in the caller). Filters
    // pushed into scans and extends, and the keys of hash joins, are never volatile:
    // FilterPushDownOptimizer leaves volatile predicates in their FILTER and keeps volatile keys
    // out of joins.
    case LogicalOperatorType::ACCUMULATE:
    case LogicalOperatorType::ALTER:
    case LogicalOperatorType::ANALYZE:
    case LogicalOperatorType::ATTACH_DATABASE:
    case LogicalOperatorType::COPY_FROM:
    case LogicalOperatorType::COPY_TO:
    case LogicalOperatorType::COUNT_ANTI_EDGE_CHAIN:
    case LogicalOperatorType::COUNT_EXTEND_CHAIN:
    case LogicalOperatorType::COUNT_REL_TABLE:
    case LogicalOperatorType::CREATE_CONSTRAINT:
    case LogicalOperatorType::CREATE_GRAPH:
    case LogicalOperatorType::CREATE_INDEX:
    case LogicalOperatorType::CREATE_MACRO:
    case LogicalOperatorType::CREATE_SEQUENCE:
    case LogicalOperatorType::CREATE_TABLE:
    case LogicalOperatorType::CREATE_TYPE:
    case LogicalOperatorType::CROSS_PRODUCT:
    case LogicalOperatorType::DELETE:
    case LogicalOperatorType::DETACH_DATABASE:
    case LogicalOperatorType::DROP:
    case LogicalOperatorType::DROP_CONSTRAINT:
    case LogicalOperatorType::DUMMY_SCAN:
    case LogicalOperatorType::DUMMY_SINK:
    case LogicalOperatorType::EMPTY_RESULT:
    case LogicalOperatorType::EXPLAIN:
    case LogicalOperatorType::EXPORT_DATABASE:
    case LogicalOperatorType::EXPRESSIONS_SCAN:
    case LogicalOperatorType::EXTEND:
    case LogicalOperatorType::EXTENSION:
    case LogicalOperatorType::EXTENSION_CLAUSE:
    case LogicalOperatorType::FLATTEN:
    case LogicalOperatorType::GROUPED_REACHABLE_COUNT:
    case LogicalOperatorType::HASH_JOIN:
    case LogicalOperatorType::IMPORT_DATABASE:
    case LogicalOperatorType::INDEX_LOOK_UP:
    case LogicalOperatorType::INSERT:
    case LogicalOperatorType::INTERSECT:
    case LogicalOperatorType::MERGE:
    case LogicalOperatorType::MULTIPLICITY_REDUCER:
    case LogicalOperatorType::NODE_LABEL_FILTER:
    case LogicalOperatorType::NOOP:
    case LogicalOperatorType::PACKED_EXTEND:
    case LogicalOperatorType::PARTITIONER:
    case LogicalOperatorType::PATH_PROPERTY_PROBE:
    case LogicalOperatorType::REACHABLE_COUNT:
    case LogicalOperatorType::REL_DEGREE_TABLE:
    case LogicalOperatorType::SCAN_NODE_TABLE:
    case LogicalOperatorType::SEMI_MASKER:
    case LogicalOperatorType::SET_PROPERTY:
    case LogicalOperatorType::STANDALONE_CALL:
    case LogicalOperatorType::TABLE_FUNCTION_CALL:
    case LogicalOperatorType::TRANSACTION:
    case LogicalOperatorType::UNION_ALL:
    case LogicalOperatorType::UNWIND_DEDUPLICATE:
    case LogicalOperatorType::USE_DATABASE:
    case LogicalOperatorType::USE_GRAPH:
        return false;
    }
    return false;
}

#pragma pop_macro("DELETE")

bool subtreeHasEffects(const LogicalOperator& op, bool (*matches)(const Expression&)) {
    if (getStaticOperatorTraits(op.getOperatorType()).sideEffect != SideEffectClass::PURE) {
        return true;
    }
    if (operatorHasExpr(op, matches)) {
        return true;
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        if (subtreeHasEffects(*op.getChild(i), matches)) {
            return true;
        }
    }
    return false;
}

bool subtreeHasObservableSideEffects(const LogicalOperator& op) {
    return subtreeHasEffects(op, hasStateMutatingVolatile);
}

} // namespace

bool subtreeHasVolatileEffects(const LogicalOperator& op) {
    return subtreeHasEffects(op, ExpressionVisitor::isVolatile);
}

namespace {

// ---------------------------------------------------------------------------
// Canonical expression & subquery keys (alpha-equivalent for subquery locals)
// ---------------------------------------------------------------------------

void appendLenPrefixed(std::string& out, std::string_view s) {
    out += std::to_string(s.size());
    out.push_back(':');
    out.append(s);
    out.push_back(';');
}

struct SubqueryCanonContext {
    // Canonical keys recorded at the HASH_JOIN [MARK] that evaluates each correlated EXISTS
    // subquery, using the exact probe schema in scope at evaluation time. Caching here preserves
    // correlated-vs-local classification even if a later WITH drops the correlated variable while
    // projecting the boolean mark column.
    std::unordered_map<std::string, std::optional<std::string>> markSubqueryKeys;
    // Projection uniqueNames produced by uncorrelated EXISTS CROSS_PRODUCT branches.
    std::unordered_set<std::string> uncorrelatedSubqueryNames;
};

using local_var_map_t = std::unordered_map<std::string, std::string>;

std::optional<std::string> canonicalizeExpr(const Expression& expr, const Schema* outerSchema,
    const local_var_map_t& localVars, uint32_t depth, const SubqueryCanonContext& ctx);

std::string serializeEntries(const NodeOrRelExpression& pattern) {
    std::vector<std::pair<std::string, table_id_t>> tables;
    tables.reserve(pattern.getNumEntries());
    for (auto* entry : pattern.getEntries()) {
        tables.emplace_back(pattern.getDbName(entry), entry->getTableID());
    }
    std::sort(tables.begin(), tables.end());
    std::string out = "[";
    for (const auto& [dbName, tableID] : tables) {
        appendLenPrefixed(out, dbName);
        out += std::to_string(tableID);
        out.push_back(',');
    }
    out.push_back(']');
    return out;
}

bool isOuterPattern(const NodeOrRelExpression& pattern, const Schema* outerSchema,
    const local_var_map_t& enclosingLocalVars) {
    if (enclosingLocalVars.contains(pattern.getUniqueName())) {
        return true;
    }
    if (outerSchema == nullptr) {
        return false;
    }
    if (outerSchema->isExpressionInScope(pattern)) {
        return true;
    }
    if (!pattern.isEmpty()) {
        if (pattern.getDataType().getLogicalTypeID() == LogicalTypeID::NODE) {
            return outerSchema->isExpressionInScope(*pattern.getInternalID());
        }
        if (pattern.getDataType().getLogicalTypeID() == LogicalTypeID::REL &&
            pattern.hasPropertyExpression(InternalKeyword::ID)) {
            return outerSchema->isExpressionInScope(*pattern.getInternalID());
        }
    }
    return false;
}

std::optional<std::string> canonicalizeSubqueryBody(const SubqueryExpression& sub,
    const Schema* outerSchema, const local_var_map_t& enclosingLocalVars, uint32_t depth,
    const SubqueryCanonContext& ctx) {
    if (ExpressionVisitor::isVolatile(sub)) {
        return std::nullopt;
    }
    local_var_map_t localVars = enclosingLocalVars;
    uint32_t nextLocalNode = 0;
    uint32_t nextLocalRel = 0;

    const auto* qgc = sub.getQueryGraphCollection();
    std::string out = "SUBQ(";
    out += std::to_string(static_cast<uint8_t>(sub.getSubqueryType()));
    out.push_back(',');
    out += std::to_string(qgc->getNumQueryGraphs());
    out.push_back(';');

    auto resolvePatternKey = [&](const NodeOrRelExpression& pat) -> std::string {
        auto it = localVars.find(pat.getUniqueName());
        if (it != localVars.end()) {
            return it->second;
        }
        return "O:" + pat.getUniqueName();
    };

    for (auto gIdx = 0u; gIdx < qgc->getNumQueryGraphs(); ++gIdx) {
        const auto* qg = qgc->getQueryGraph(gIdx);
        for (const auto& node : qg->getQueryNodes()) {
            if (!isOuterPattern(*node, outerSchema, enclosingLocalVars)) {
                localVars.emplace(node->getUniqueName(),
                    "$L" + std::to_string(depth) + "_" + std::to_string(nextLocalNode++));
            }
        }
        for (const auto& rel : qg->getQueryRels()) {
            if (!isOuterPattern(*rel, outerSchema, enclosingLocalVars)) {
                localVars.emplace(rel->getUniqueName(),
                    "$R" + std::to_string(depth) + "_" + std::to_string(nextLocalRel++));
            }
        }

        std::vector<std::string> nodeKeys;
        nodeKeys.reserve(qg->getNumQueryNodes());
        for (const auto& node : qg->getQueryNodes()) {
            std::string nk = "N(";
            appendLenPrefixed(nk, resolvePatternKey(*node));
            nk += serializeEntries(*node);
            nk.push_back(')');
            nodeKeys.push_back(std::move(nk));
        }
        std::sort(nodeKeys.begin(), nodeKeys.end());

        std::vector<std::string> relKeys;
        relKeys.reserve(qg->getNumQueryRels());
        for (const auto& rel : qg->getQueryRels()) {
            auto srcKey = resolvePatternKey(*rel->getSrcNode());
            auto dstKey = resolvePatternKey(*rel->getDstNode());
            const auto dir = rel->getDirectionType();
            if (dir == RelDirectionType::BOTH && !rel->isRecursive() && dstKey < srcKey) {
                std::swap(srcKey, dstKey);
            }
            std::string rk = "R(";
            appendLenPrefixed(rk, resolvePatternKey(*rel));
            rk += std::to_string(static_cast<uint8_t>(dir));
            rk.push_back(',');
            rk += std::to_string(static_cast<uint8_t>(rel->getRelType()));
            rk.push_back(',');
            appendLenPrefixed(rk, srcKey);
            appendLenPrefixed(rk, dstKey);
            rk += serializeEntries(*rel);
            if (rel->isRecursive()) {
                const auto* recInfo = rel->getRecursiveInfo();
                if (recInfo == nullptr || recInfo->bindData == nullptr) {
                    return std::nullopt;
                }
                if ((recInfo->nodePredicate != nullptr &&
                        ExpressionVisitor::isVolatile(*recInfo->nodePredicate)) ||
                    (recInfo->relPredicate != nullptr &&
                        ExpressionVisitor::isVolatile(*recInfo->relPredicate)) ||
                    (recInfo->bindData->weightPropertyExpr != nullptr &&
                        ExpressionVisitor::isVolatile(*recInfo->bindData->weightPropertyExpr))) {
                    return std::nullopt;
                }
                local_var_map_t recLocalVars = localVars;
                if (recInfo->node != nullptr) {
                    recLocalVars[recInfo->node->getUniqueName()] = "$RN" + std::to_string(depth);
                }
                if (recInfo->nodeCopy != nullptr) {
                    recLocalVars[recInfo->nodeCopy->getUniqueName()] =
                        "$RN" + std::to_string(depth);
                }
                if (recInfo->rel != nullptr) {
                    recLocalVars[recInfo->rel->getUniqueName()] = "$RR" + std::to_string(depth);
                }
                rk += ",REC(";
                rk += std::to_string(recInfo->bindData->lowerBound);
                rk.push_back(',');
                rk += std::to_string(recInfo->bindData->upperBound);
                rk.push_back(',');
                rk += std::to_string(static_cast<uint8_t>(recInfo->bindData->semantic));
                rk.push_back(',');
                rk += std::to_string(static_cast<uint8_t>(recInfo->bindData->extendDirection));
                rk.push_back(',');
                rk += recInfo->node != nullptr ? serializeEntries(*recInfo->node) : "[]";
                rk.push_back(',');
                rk += recInfo->rel != nullptr ? serializeEntries(*recInfo->rel) : "[]";
                rk.push_back(',');
                if (recInfo->nodePredicate != nullptr) {
                    auto np = canonicalizeExpr(*recInfo->nodePredicate, outerSchema, recLocalVars,
                        depth + 1, ctx);
                    if (!np) {
                        return std::nullopt;
                    }
                    appendLenPrefixed(rk, *np);
                } else {
                    rk += "0:;";
                }
                if (recInfo->relPredicate != nullptr) {
                    auto rp = canonicalizeExpr(*recInfo->relPredicate, outerSchema, recLocalVars,
                        depth + 1, ctx);
                    if (!rp) {
                        return std::nullopt;
                    }
                    appendLenPrefixed(rk, *rp);
                } else {
                    rk += "0:;";
                }
                if (recInfo->bindData->weightPropertyExpr != nullptr) {
                    auto wp = canonicalizeExpr(*recInfo->bindData->weightPropertyExpr, outerSchema,
                        recLocalVars, depth + 1, ctx);
                    if (!wp) {
                        return std::nullopt;
                    }
                    appendLenPrefixed(rk, *wp);
                } else {
                    rk += "0:;";
                }
                rk.push_back(')');
            }
            rk.push_back(')');
            relKeys.push_back(std::move(rk));
        }
        std::sort(relKeys.begin(), relKeys.end());

        out += "G(";
        out += std::to_string(nodeKeys.size());
        out.push_back(',');
        for (const auto& nk : nodeKeys) {
            appendLenPrefixed(out, nk);
        }
        out += std::to_string(relKeys.size());
        out.push_back(',');
        for (const auto& rk : relKeys) {
            appendLenPrefixed(out, rk);
        }
        out.push_back(')');
    }

    if (sub.hasWhereExpression()) {
        auto whereKey =
            canonicalizeExpr(*sub.getWhereExpression(), outerSchema, localVars, depth + 1, ctx);
        if (!whereKey) {
            return std::nullopt;
        }
        out += "W(";
        appendLenPrefixed(out, *whereKey);
        out.push_back(')');
    } else {
        out += "W()";
    }
    out.push_back(')');
    return out;
}

void splitOperandsForCanon(ExpressionType type, const Expression& expr,
    std::vector<const Expression*>& operands) {
    if (expr.expressionType != type) {
        operands.push_back(&expr);
        return;
    }
    for (auto i = 0u; i < expr.getNumChildren(); ++i) {
        splitOperandsForCanon(type, *expr.getChild(i), operands);
    }
}

std::optional<std::string> canonicalizeExpr(const Expression& expr, const Schema* outerSchema,
    const local_var_map_t& localVars, uint32_t depth, const SubqueryCanonContext& ctx) {
    if (ExpressionVisitor::isVolatile(expr)) {
        return std::nullopt;
    }
    // Exhaustive over ExpressionType (no default: label).
    switch (expr.expressionType) {
    case ExpressionType::LITERAL: {
        const auto& lit = expr.constCast<LiteralExpression>();
        std::string out = "LIT(";
        appendLenPrefixed(out, lit.getDataType().toString());
        if (lit.isNull()) {
            out += "N)";
        } else {
            out += "V";
            appendLenPrefixed(out, lit.getValueRef().toString());
            out.push_back(')');
        }
        return out;
    }
    case ExpressionType::PARAMETER: {
        std::string out = "PARAM(";
        appendLenPrefixed(out, expr.getDataType().toString());
        appendLenPrefixed(out, expr.getUniqueName());
        out.push_back(')');
        return out;
    }
    case ExpressionType::PROPERTY: {
        const auto& prop = expr.constCast<PropertyExpression>();
        std::string out = "PROP(";
        appendLenPrefixed(out, prop.getDataType().toString());
        auto it = localVars.find(prop.getVariableName());
        if (it != localVars.end()) {
            appendLenPrefixed(out, it->second);
        } else {
            appendLenPrefixed(out, "O:" + prop.getVariableName());
        }
        appendLenPrefixed(out, prop.getPropertyName());
        out.push_back(')');
        return out;
    }
    case ExpressionType::VARIABLE:
    case ExpressionType::PATTERN: {
        std::string out = expr.expressionType == ExpressionType::VARIABLE ? "VAR(" : "PAT(";
        appendLenPrefixed(out, expr.getDataType().toString());
        auto it = localVars.find(expr.getUniqueName());
        if (it != localVars.end()) {
            appendLenPrefixed(out, it->second);
        } else {
            appendLenPrefixed(out, "O:" + expr.getUniqueName());
        }
        out.push_back(')');
        return out;
    }
    case ExpressionType::NOT: {
        if (expr.getNumChildren() != 1) {
            return std::nullopt;
        }
        const auto& child = *expr.getChild(0);
        if (child.expressionType == ExpressionType::NOT && child.getNumChildren() == 1) {
            return canonicalizeExpr(*child.getChild(0), outerSchema, localVars, depth, ctx);
        }
        auto ck = canonicalizeExpr(child, outerSchema, localVars, depth, ctx);
        if (!ck) {
            return std::nullopt;
        }
        std::string out = "NOT(";
        appendLenPrefixed(out, *ck);
        out.push_back(')');
        return out;
    }
    case ExpressionType::AND:
    case ExpressionType::OR: {
        std::vector<const Expression*> parts;
        splitOperandsForCanon(expr.expressionType, expr, parts);
        std::vector<std::string> keys;
        keys.reserve(parts.size());
        for (const auto* part : parts) {
            auto pk = canonicalizeExpr(*part, outerSchema, localVars, depth, ctx);
            if (!pk) {
                return std::nullopt;
            }
            keys.push_back(std::move(*pk));
        }
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        std::string out = expr.expressionType == ExpressionType::AND ? "AND(" : "OR(";
        out += std::to_string(keys.size());
        out.push_back(',');
        for (const auto& k : keys) {
            appendLenPrefixed(out, k);
        }
        out.push_back(')');
        return out;
    }
    case ExpressionType::XOR: {
        if (expr.getNumChildren() != 2) {
            return std::nullopt;
        }
        auto lk = canonicalizeExpr(*expr.getChild(0), outerSchema, localVars, depth, ctx);
        auto rk = canonicalizeExpr(*expr.getChild(1), outerSchema, localVars, depth, ctx);
        if (!lk || !rk) {
            return std::nullopt;
        }
        if (*rk < *lk) {
            std::swap(*lk, *rk);
        }
        std::string out = "XOR(";
        appendLenPrefixed(out, *lk);
        appendLenPrefixed(out, *rk);
        out.push_back(')');
        return out;
    }
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS: {
        if (expr.getNumChildren() != 2) {
            return std::nullopt;
        }
        auto left = expr.getChild(0);
        auto right = expr.getChild(1);
        auto lk = canonicalizeExpr(*left, outerSchema, localVars, depth, ctx);
        auto rk = canonicalizeExpr(*right, outerSchema, localVars, depth, ctx);
        if (!lk || !rk) {
            return std::nullopt;
        }
        auto cmpType = expr.expressionType;
        if (left->getDataType() == right->getDataType()) {
            if (cmpType == ExpressionType::EQUALS || cmpType == ExpressionType::NOT_EQUALS) {
                if (*rk < *lk) {
                    std::swap(*lk, *rk);
                }
            } else if (cmpType == ExpressionType::LESS_THAN) {
                cmpType = ExpressionType::GREATER_THAN;
                std::swap(*lk, *rk);
            } else if (cmpType == ExpressionType::LESS_THAN_EQUALS) {
                cmpType = ExpressionType::GREATER_THAN_EQUALS;
                std::swap(*lk, *rk);
            }
        }
        std::string out = "CMP(";
        out += std::to_string(static_cast<uint8_t>(cmpType));
        out.push_back(',');
        appendLenPrefixed(out, expr.getDataType().toString());
        appendLenPrefixed(out, *lk);
        appendLenPrefixed(out, *rk);
        out.push_back(')');
        return out;
    }
    case ExpressionType::IS_NULL:
    case ExpressionType::IS_NOT_NULL: {
        if (expr.getNumChildren() != 1) {
            return std::nullopt;
        }
        auto ck = canonicalizeExpr(*expr.getChild(0), outerSchema, localVars, depth, ctx);
        if (!ck) {
            return std::nullopt;
        }
        std::string out =
            expr.expressionType == ExpressionType::IS_NULL ? "IS_NULL(" : "IS_NOT_NULL(";
        appendLenPrefixed(out, *ck);
        out.push_back(')');
        return out;
    }
    case ExpressionType::FUNCTION: {
        const auto& fn = expr.constCast<ScalarFunctionExpression>();
        std::string out = "FN(";
        appendLenPrefixed(out, fn.getFunction().name);
        appendLenPrefixed(out, expr.getDataType().toString());
        out += std::to_string(expr.getNumChildren());
        out.push_back(',');
        for (auto i = 0u; i < expr.getNumChildren(); ++i) {
            auto ck = canonicalizeExpr(*expr.getChild(i), outerSchema, localVars, depth, ctx);
            if (!ck) {
                return std::nullopt;
            }
            appendLenPrefixed(out, *ck);
        }
        out.push_back(')');
        return out;
    }
    case ExpressionType::CASE_ELSE: {
        const auto& ce = expr.constCast<CaseExpression>();
        std::string out = "CASE(";
        appendLenPrefixed(out, expr.getDataType().toString());
        out += std::to_string(ce.getNumCaseAlternatives());
        out.push_back(',');
        for (auto i = 0u; i < ce.getNumCaseAlternatives(); ++i) {
            const auto* alt = ce.getCaseAlternative(i);
            auto wk = canonicalizeExpr(*alt->whenExpression, outerSchema, localVars, depth, ctx);
            auto tk = canonicalizeExpr(*alt->thenExpression, outerSchema, localVars, depth, ctx);
            if (!wk || !tk) {
                return std::nullopt;
            }
            appendLenPrefixed(out, *wk);
            appendLenPrefixed(out, *tk);
        }
        auto ek = canonicalizeExpr(*ce.getElseExpression(), outerSchema, localVars, depth, ctx);
        if (!ek) {
            return std::nullopt;
        }
        appendLenPrefixed(out, *ek);
        out.push_back(')');
        return out;
    }
    case ExpressionType::SUBQUERY: {
        const auto& sub = expr.constCast<SubqueryExpression>();
        if (depth == 0) {
            auto it = ctx.markSubqueryKeys.find(sub.getUniqueName());
            if (it != ctx.markSubqueryKeys.end()) {
                return it->second;
            }
            if (sub.getSubqueryType() == SubqueryType::EXISTS &&
                ctx.uncorrelatedSubqueryNames.contains(sub.getUniqueName())) {
                return canonicalizeSubqueryBody(sub, /*outerSchema=*/nullptr, localVars, depth,
                    ctx);
            }
            std::string out = "RAW(";
            appendLenPrefixed(out, expr.getDataType().toString());
            appendLenPrefixed(out, expr.getUniqueName());
            out.push_back(')');
            return out;
        }
        return canonicalizeSubqueryBody(sub, outerSchema, localVars, depth, ctx);
    }
    case ExpressionType::AGGREGATE_FUNCTION:
    case ExpressionType::PATH:
    case ExpressionType::LAMBDA: {
        if (!localVars.empty()) {
            return std::nullopt;
        }
        std::string out = "RAW(";
        appendLenPrefixed(out, expr.getDataType().toString());
        appendLenPrefixed(out, expr.getUniqueName());
        out.push_back(')');
        return out;
    }
    case ExpressionType::STAR:
    case ExpressionType::GRAPH:
    case ExpressionType::INVALID:
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::string> canonicalKey(const Expression& expr, const SubqueryCanonContext& ctx) {
    static const local_var_map_t emptyLocalVars;
    return canonicalizeExpr(expr, /*outerSchema=*/nullptr, emptyLocalVars, /*depth=*/0, ctx);
}

// ---------------------------------------------------------------------------
// Helpers: detect complementary predicates within a single AND / OR
// ---------------------------------------------------------------------------

/// Whether IS_NULL(x) and IS_NOT_NULL(x) are both among the operands: exactly one of them is
/// true, never NULL.
bool hasNullCheckComplements(const expression_vector& operands, const SubqueryCanonContext& ctx) {
    std::unordered_set<std::string> isNull, isNotNull;
    for (const auto& operand : operands) {
        if (operand->getNumChildren() == 0) {
            continue;
        }
        if (operand->expressionType == ExpressionType::IS_NULL) {
            auto key = canonicalKey(*operand->getChild(0), ctx);
            if (!key) {
                continue;
            }
            if (isNotNull.contains(*key)) {
                return true;
            }
            isNull.insert(std::move(*key));
        } else if (operand->expressionType == ExpressionType::IS_NOT_NULL) {
            auto key = canonicalKey(*operand->getChild(0), ctx);
            if (!key) {
                continue;
            }
            if (isNull.contains(*key)) {
                return true;
            }
            isNotNull.insert(std::move(*key));
        }
    }
    return false;
}

/// Whether p and NOT(p) are both among the operands: never both true, but both NULL when p is.
bool hasNotComplements(const expression_vector& operands, const SubqueryCanonContext& ctx) {
    std::unordered_set<std::string> positives, negated;
    for (const auto& operand : operands) {
        auto key = canonicalKey(*operand, ctx);
        if (key && negated.contains(*key)) {
            return true;
        }
        if (operand->expressionType == ExpressionType::NOT && operand->getNumChildren() == 1) {
            auto childKey = canonicalKey(*operand->getChild(0), ctx);
            if (childKey) {
                if (positives.contains(*childKey)) {
                    return true;
                }
                negated.insert(std::move(*childKey));
            }
        }
        if (key) {
            positives.insert(std::move(*key));
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Guaranteed predicates propagated bottom-up across operators / WITH clauses
// ---------------------------------------------------------------------------

struct GuaranteedFacts {
    std::unordered_set<std::string> truePreds;
    std::unordered_set<std::string> falsePreds;
    std::unordered_set<std::string> isNullExprs;
    std::unordered_set<std::string> isNotNullExprs;

    bool empty() const {
        return truePreds.empty() && falsePreds.empty() && isNullExprs.empty() &&
               isNotNullExprs.empty();
    }

    void mergeFrom(const GuaranteedFacts& other) {
        truePreds.insert(other.truePreds.begin(), other.truePreds.end());
        falsePreds.insert(other.falsePreds.begin(), other.falsePreds.end());
        isNullExprs.insert(other.isNullExprs.begin(), other.isNullExprs.end());
        isNotNullExprs.insert(other.isNotNullExprs.begin(), other.isNotNullExprs.end());
    }
};

bool isAlwaysFalse(const Expression& expr, const GuaranteedFacts& facts,
    const SubqueryCanonContext& ctx);

bool isAlwaysTrue(const Expression& expr, const GuaranteedFacts& facts,
    const SubqueryCanonContext& ctx) {
    // Exhaustive over ExpressionType (no default: label).
    switch (expr.expressionType) {
    case ExpressionType::LITERAL: {
        const auto& lit = expr.constCast<LiteralExpression>();
        return !lit.isNull() && lit.getValueRef().getValue<bool>();
    }
    case ExpressionType::NOT:
        return expr.getNumChildren() == 1 && isAlwaysFalse(*expr.getChild(0), facts, ctx);
    case ExpressionType::AND:
        return expr.getNumChildren() == 2 && isAlwaysTrue(*expr.getChild(0), facts, ctx) &&
               isAlwaysTrue(*expr.getChild(1), facts, ctx);
    case ExpressionType::OR:
        return expr.getNumChildren() == 2 && (isAlwaysTrue(*expr.getChild(0), facts, ctx) ||
                                                 isAlwaysTrue(*expr.getChild(1), facts, ctx));
    case ExpressionType::IS_NULL: {
        if (expr.getNumChildren() != 1) {
            return false;
        }
        auto ck = canonicalKey(*expr.getChild(0), ctx);
        return ck && facts.isNullExprs.contains(*ck);
    }
    case ExpressionType::IS_NOT_NULL: {
        if (expr.getNumChildren() != 1) {
            return false;
        }
        auto ck = canonicalKey(*expr.getChild(0), ctx);
        return ck && facts.isNotNullExprs.contains(*ck);
    }
    case ExpressionType::XOR:
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS:
    case ExpressionType::PROPERTY:
    case ExpressionType::VARIABLE:
    case ExpressionType::PARAMETER:
    case ExpressionType::FUNCTION:
    case ExpressionType::AGGREGATE_FUNCTION:
    case ExpressionType::SUBQUERY:
    case ExpressionType::CASE_ELSE: {
        auto key = canonicalKey(expr, ctx);
        return key && facts.truePreds.contains(*key);
    }
    case ExpressionType::STAR:
    case ExpressionType::PATH:
    case ExpressionType::PATTERN:
    case ExpressionType::GRAPH:
    case ExpressionType::LAMBDA:
    case ExpressionType::INVALID:
        return false;
    }
    return false;
}

bool isAlwaysFalse(const Expression& expr, const GuaranteedFacts& facts,
    const SubqueryCanonContext& ctx) {
    // Exhaustive over ExpressionType (no default: label).
    switch (expr.expressionType) {
    case ExpressionType::LITERAL: {
        const auto& lit = expr.constCast<LiteralExpression>();
        return !lit.isNull() && !lit.getValueRef().getValue<bool>();
    }
    case ExpressionType::NOT:
        return expr.getNumChildren() == 1 && isAlwaysTrue(*expr.getChild(0), facts, ctx);
    case ExpressionType::AND:
        return expr.getNumChildren() == 2 && (isAlwaysFalse(*expr.getChild(0), facts, ctx) ||
                                                 isAlwaysFalse(*expr.getChild(1), facts, ctx));
    case ExpressionType::OR:
        return expr.getNumChildren() == 2 && isAlwaysFalse(*expr.getChild(0), facts, ctx) &&
               isAlwaysFalse(*expr.getChild(1), facts, ctx);
    case ExpressionType::IS_NULL: {
        if (expr.getNumChildren() != 1) {
            return false;
        }
        auto ck = canonicalKey(*expr.getChild(0), ctx);
        return ck && facts.isNotNullExprs.contains(*ck);
    }
    case ExpressionType::IS_NOT_NULL: {
        if (expr.getNumChildren() != 1) {
            return false;
        }
        auto ck = canonicalKey(*expr.getChild(0), ctx);
        return ck && facts.isNullExprs.contains(*ck);
    }
    case ExpressionType::XOR:
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS:
    case ExpressionType::PROPERTY:
    case ExpressionType::VARIABLE:
    case ExpressionType::PARAMETER:
    case ExpressionType::FUNCTION:
    case ExpressionType::AGGREGATE_FUNCTION:
    case ExpressionType::SUBQUERY:
    case ExpressionType::CASE_ELSE: {
        auto key = canonicalKey(expr, ctx);
        return key && facts.falsePreds.contains(*key);
    }
    case ExpressionType::STAR:
    case ExpressionType::PATH:
    case ExpressionType::PATTERN:
    case ExpressionType::GRAPH:
    case ExpressionType::LAMBDA:
    case ExpressionType::INVALID:
        return false;
    }
    return false;
}

void recordGuaranteedPredicate(const std::shared_ptr<Expression>& predicate, GuaranteedFacts& facts,
    const SubqueryCanonContext& ctx) {
    for (const auto& conjunct : predicate->splitOnAND()) {
        if (ExpressionVisitor::isVolatile(*conjunct)) {
            continue;
        }
        if (conjunct->expressionType == ExpressionType::IS_NULL &&
            conjunct->getNumChildren() == 1) {
            if (auto ck = canonicalKey(*conjunct->getChild(0), ctx)) {
                facts.isNullExprs.insert(std::move(*ck));
            }
        } else if (conjunct->expressionType == ExpressionType::IS_NOT_NULL &&
                   conjunct->getNumChildren() == 1) {
            if (auto ck = canonicalKey(*conjunct->getChild(0), ctx)) {
                facts.isNotNullExprs.insert(std::move(*ck));
            }
        } else if (conjunct->expressionType == ExpressionType::NOT &&
                   conjunct->getNumChildren() == 1) {
            const auto& inner = *conjunct->getChild(0);
            if (inner.expressionType == ExpressionType::IS_NULL && inner.getNumChildren() == 1) {
                if (auto ck = canonicalKey(*inner.getChild(0), ctx)) {
                    facts.isNotNullExprs.insert(std::move(*ck));
                }
            } else if (inner.expressionType == ExpressionType::IS_NOT_NULL &&
                       inner.getNumChildren() == 1) {
                if (auto ck = canonicalKey(*inner.getChild(0), ctx)) {
                    facts.isNullExprs.insert(std::move(*ck));
                }
            } else if (auto ik = canonicalKey(inner, ctx)) {
                facts.falsePreds.insert(std::move(*ik));
            }
        } else if (auto key = canonicalKey(*conjunct, ctx)) {
            facts.truePreds.insert(std::move(*key));
        }
    }
}

// ---------------------------------------------------------------------------
// Helper: build a boolean literal expression
// ---------------------------------------------------------------------------

std::shared_ptr<Expression> boolLiteral(bool v) {
    return std::make_shared<LiteralExpression>(Value(v),
        std::string("_lit_") + (v ? "true" : "false"));
}

// ---------------------------------------------------------------------------
// Helper: build AND / OR / NOT over already-boolean children
// ---------------------------------------------------------------------------

// The children must already be BOOL: unlike the binder, this skips implicit casts.
std::shared_ptr<Expression> boolOperator(ExpressionType type, expression_vector children) {
    for ([[maybe_unused]] auto& child : children) {
        DASSERT(child->getDataType().getLogicalTypeID() == LogicalTypeID::BOOL);
    }
    auto functionName = ExpressionTypeUtil::toString(type);
    scalar_func_exec_t execFunc;
    VectorBooleanFunction::bindExecFunction(type, children, execFunc);
    scalar_func_select_t selectFunc;
    VectorBooleanFunction::bindSelectFunction(type, children, selectFunc);
    std::vector<LogicalTypeID> inputTypeIDs(children.size(), LogicalTypeID::BOOL);
    auto uniqueName = ScalarFunctionExpression::getUniqueName(functionName, children);
    auto function = std::make_unique<ScalarFunction>(functionName, std::move(inputTypeIDs),
        LogicalTypeID::BOOL, execFunc, selectFunc);
    return std::make_shared<ScalarFunctionExpression>(type, std::move(function),
        std::make_unique<FunctionBindData>(LogicalType::BOOL()), std::move(children), uniqueName);
}

// Collects the operands of nested ANDs or ORs (type).
void splitOperands(ExpressionType type, const std::shared_ptr<Expression>& expr,
    expression_vector& operands) {
    if (expr->expressionType != type) {
        operands.push_back(expr);
        return;
    }
    for (auto i = 0u; i < expr->getNumChildren(); ++i) {
        splitOperands(type, expr->getChild(i), operands);
    }
}

// AND and OR are binary, so several operands are chained left-deep.
std::shared_ptr<Expression> chainBoolOperator(ExpressionType type,
    const expression_vector& operands) {
    auto result = operands[0];
    for (auto i = 1u; i < operands.size(); ++i) {
        result = boolOperator(type, {result, operands[i]});
    }
    return result;
}

// ---------------------------------------------------------------------------
// Core folding  (tree-propagating version)
// ---------------------------------------------------------------------------

/// Recursively simplify a boolean expression through constant folding and
/// algebraic simplification (bottom-up tree propagation).
///
/// Returns `nullptr` when the expression is already as simple as it can be.
/// Otherwise returns a simplified expression: a LiteralExpression when the
/// whole expression is always-true or always-false, or a non-literal when
/// a subtree collapsed (e.g. `AND(true, x)` -> `x`).
///
/// `nullAsFalse` is true where only a TRUE result keeps a row, i.e. directly under the filter
/// and through AND/OR. There NULL may be treated as false; under NOT it may not, so folds that
/// depend on it (NULL literals, NOT(p)/p pairs) are skipped.
std::shared_ptr<Expression> foldBool(const std::shared_ptr<Expression>& expr, bool nullAsFalse,
    const SubqueryCanonContext& ctx) {
    // --- NOT -----------------------------------------------------------
    if (expr->expressionType == ExpressionType::NOT) {
        auto child = expr->getChild(0);
        auto folded = foldBool(child, false /* nullAsFalse */, ctx);
        auto effective = folded ? folded : child;
        if (effective->expressionType == ExpressionType::LITERAL) {
            auto& lit = effective->constCast<LiteralExpression>();
            if (lit.isNull()) {
                return effective; // NOT NULL is NULL
            }
            return boolLiteral(!lit.getValue().getValue<bool>());
        }
        // NOT(NOT(x)) -> x. NOT NOT NULL is NULL, so x folds under this NOT's own NULL rule.
        if (effective->expressionType == ExpressionType::NOT && effective->getNumChildren() == 1) {
            auto inner = effective->getChild(0);
            auto innerFolded = foldBool(inner, nullAsFalse, ctx);
            return innerFolded ? innerFolded : inner;
        }
        return folded ? boolOperator(ExpressionType::NOT, {folded}) : nullptr;
    }

    // --- AND -----------------------------------------------------------
    if (expr->expressionType == ExpressionType::AND) {
        expression_vector parts;
        splitOperands(ExpressionType::AND, expr, parts);
        expression_vector kept;
        bool anyChanged = false;

        // 1) Fold each child; short-circuit on false; drop true.
        for (auto& part : parts) {
            auto folded = foldBool(part, nullAsFalse, ctx);
            auto effective = folded ? folded : part;
            if (folded) {
                anyChanged = true;
            }
            if (effective->expressionType == ExpressionType::LITERAL) {
                auto& lit = effective->constCast<LiteralExpression>();
                if (lit.isNull() && !nullAsFalse) {
                    kept.push_back(effective);
                    continue;
                }
                if (lit.isNull() || !lit.getValue().getValue<bool>()) {
                    return boolLiteral(false); // false AND ... === false
                }
                // true conjunct is a no-op - drop it.
                anyChanged = true;
                continue;
            }
            // An AND that folding produced, e.g. from NOT(NOT(p AND q)), joins this one.
            splitOperands(ExpressionType::AND, effective, kept);
        }

        // 2) Contradictions among kept children. p AND NOT(p) is NULL, not false, when p is NULL.
        if (hasNullCheckComplements(kept, ctx) || (nullAsFalse && hasNotComplements(kept, ctx))) {
            return boolLiteral(false);
        }

        // 3) All conjuncts were true.
        if (kept.empty()) {
            return boolLiteral(true);
        }

        // 4) Single remaining child - e.g. AND(true, x) -> x.
        if (kept.size() == 1) {
            return kept[0];
        }

        // 5) Several children remain: rebuild the AND from them.
        return anyChanged ? chainBoolOperator(ExpressionType::AND, kept) : nullptr;
    }

    // --- OR ------------------------------------------------------------
    if (expr->expressionType == ExpressionType::OR) {
        // 1) Fold all operands of the nested ORs in one pass.
        std::vector<std::shared_ptr<Expression>> folded;
        bool anyChanged = false;
        expression_vector parts;
        splitOperands(ExpressionType::OR, expr, parts);
        for (auto& part : parts) {
            auto f = foldBool(part, nullAsFalse, ctx);
            auto eff = f ? f : part;
            if (f) {
                anyChanged = true;
            }
            // An OR that folding produced joins this one.
            splitOperands(ExpressionType::OR, eff, folded);
        }

        // 2) IS_NULL(x) OR IS_NOT_NULL(x) is always true. p OR NOT(p) is NULL when p is NULL.
        if (hasNullCheckComplements(folded, ctx)) {
            return boolLiteral(true);
        }

        // 3) Walk children; short-circuit on true, drop false.
        expression_vector kept;
        for (auto i = 0u; i < folded.size(); ++i) {
            auto& eff = folded[i];
            if (eff->expressionType == ExpressionType::LITERAL) {
                auto& lit = eff->constCast<LiteralExpression>();
                if (!lit.isNull() && lit.getValue().getValue<bool>()) {
                    return boolLiteral(true); // true OR ... === true
                }
                if (lit.isNull() && !nullAsFalse) {
                    kept.push_back(eff);
                    continue;
                }
                // false disjunct, or NULL where NULL counts as false, is a no-op.
                anyChanged = true;
                continue;
            }
            kept.push_back(eff);
        }

        // 4) All disjuncts were false.
        if (kept.empty()) {
            return boolLiteral(false);
        }

        // 5) Single remaining child - e.g. OR(false, x) -> x.
        if (kept.size() == 1) {
            return kept[0];
        }

        return anyChanged ? chainBoolOperator(ExpressionType::OR, kept) : nullptr;
    }

    return nullptr;
}

// ---------------------------------------------------------------------------
// Bottom-up plan walker with GuaranteedFacts and EmptyResult propagation
// ---------------------------------------------------------------------------

bool isEmptyResultOp(const LogicalOperator& op) {
    return op.getOperatorType() == LogicalOperatorType::EMPTY_RESULT;
}

// Also matches a REGULAR ACCUMULATE wrapping EMPTY_RESULT (kept intact on ACCUMULATE itself so
// correlated EXPRESSIONS_SCAN pointers stay valid unless the parent HASH_JOIN collapses as a
// whole).
bool isEmptyOrEmptyRegularAccumulate(const LogicalOperator& op) {
    if (isEmptyResultOp(op)) {
        return true;
    }
    if (op.getOperatorType() == LogicalOperatorType::ACCUMULATE) {
        const auto& acc = op.constCast<LogicalAccumulate>();
        if (!isOptionalAccumulate(acc.getAccumulateType()) && !acc.hasMark() &&
            op.getNumChildren() == 1 && isEmptyResultOp(*op.getChild(0))) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<LogicalOperator> makeEmptyResult(const LogicalOperator& op) {
    auto empty = std::make_shared<LogicalEmptyResult>(*op.getSchema());
    empty->computeFlatSchema();
    return empty;
}

// An empty result skips the whole child plan, so it can only replace a filter whose child
// performs no observable side effects (writes or state-mutating volatile calls).
std::shared_ptr<LogicalOperator> emptyResultUnlessSideEffects(
    const std::shared_ptr<LogicalOperator>& op) {
    if (subtreeHasObservableSideEffects(*op->getChild(0))) {
        return op;
    }
    return makeEmptyResult(*op);
}

struct VisitResult {
    std::shared_ptr<LogicalOperator> op;
    GuaranteedFacts facts;
};

VisitResult visitPlan(const std::shared_ptr<LogicalOperator>& op, SubqueryCanonContext& ctx) {
    std::vector<GuaranteedFacts> childFacts;
    childFacts.reserve(op->getNumChildren());
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        auto childRes = visitPlan(op->getChild(i), ctx);
        op->setChild(i, std::move(childRes.op));
        childFacts.push_back(std::move(childRes.facts));
    }
    op->computeFlatSchema();

    const auto sem = analyzeOperator(*op);
    // Exhaustive over BoolFoldingAction (no default: label).
    switch (sem.boolFoldingAction) {
    case BoolFoldingAction::STOP:
    case BoolFoldingAction::EMPTY_RESULT: {
        return {op, {}};
    }

    case BoolFoldingAction::FOLD_FILTER: {
        if (isEmptyResultOp(*op->getChild(0))) {
            return {makeEmptyResult(*op), {}};
        }
        auto& filter = op->constCast<LogicalFilter>();
        auto predicate = filter.getPredicate();

        if (predicate->expressionType == ExpressionType::LITERAL) {
            auto& lit = predicate->constCast<LiteralExpression>();
            if (lit.isNull() || !lit.getValue().getValue<bool>()) {
                return {emptyResultUnlessSideEffects(op), {}};
            }
            return {op->getChild(0), std::move(childFacts[0])};
        }

        auto folded = foldBool(predicate, true /* nullAsFalse */, ctx);
        if (folded != nullptr) {
            if (folded->expressionType == ExpressionType::LITERAL) {
                auto& lit = folded->constCast<LiteralExpression>();
                if (lit.isNull() || !lit.getValue().getValue<bool>()) {
                    return {emptyResultUnlessSideEffects(op), {}};
                }
                return {op->getChild(0), std::move(childFacts[0])};
            }
            predicate = folded;
        }

        // Check whether the filter contradicts predicates already guaranteed by the child plan
        // (including complementary EXISTS / NOT EXISTS predicates across WITH clauses).
        if (!childFacts[0].empty() && isAlwaysFalse(*predicate, childFacts[0], ctx)) {
            return {emptyResultUnlessSideEffects(op), {}};
        }

        recordGuaranteedPredicate(predicate, childFacts[0], ctx);

        if (folded != nullptr) {
            auto newFilter = std::make_shared<LogicalFilter>(std::move(predicate), op->getChild(0));
            newFilter->computeFlatSchema();
            return {std::move(newFilter), std::move(childFacts[0])};
        }
        return {op, std::move(childFacts[0])};
    }

    case BoolFoldingAction::COMBINE_JOIN: {
        if (op->getOperatorType() == LogicalOperatorType::HASH_JOIN) {
            const auto& join = op->constCast<LogicalHashJoin>();
            const auto joinType = join.getJoinType();

            // Record canonical key for correlated EXISTS mark joins using the exact probe schema
            // at evaluation time (before any subsequent WITH can drop correlated variables).
            if (joinType == JoinType::MARK && join.hasMark() &&
                join.getMark()->expressionType == ExpressionType::SUBQUERY) {
                const auto& sub = join.getMark()->constCast<SubqueryExpression>();
                static const local_var_map_t emptyLocalVars;
                ctx.markSubqueryKeys[sub.getUniqueName()] = canonicalizeSubqueryBody(sub,
                    op->getChild(0)->getSchema(), emptyLocalVars, /*depth=*/0, ctx);
            }

            const bool probeEmpty = isEmptyOrEmptyRegularAccumulate(*op->getChild(0));
            const bool buildEmpty = isEmptyResultOp(*op->getChild(1));
            const bool probeHasEffects = subtreeHasObservableSideEffects(*op->getChild(0));
            const bool buildHasEffects = subtreeHasObservableSideEffects(*op->getChild(1));

            // Exhaustive over JoinType (no default: label).
            switch (joinType) {
            case JoinType::INNER: {
                if ((probeEmpty && !buildHasEffects) || (buildEmpty && !probeHasEffects)) {
                    return {makeEmptyResult(*op), {}};
                }
                if (probeHasEffects || buildHasEffects) {
                    return {op, {}};
                }
                childFacts[0].mergeFrom(childFacts[1]);
                return {op, std::move(childFacts[0])};
            }
            case JoinType::MARK: {
                if (probeEmpty && !buildHasEffects) {
                    return {makeEmptyResult(*op), {}};
                }
                if (buildHasEffects) {
                    return {op, {}};
                }
                // If the build side folded to EMPTY_RESULT, no probe row can match, so mark is
                // FALSE.
                if (buildEmpty && join.hasMark()) {
                    if (auto mk = canonicalKey(*join.getMark(), ctx)) {
                        childFacts[0].falsePreds.insert(std::move(*mk));
                    }
                }
                return {op, std::move(childFacts[0])};
            }
            case JoinType::LEFT:
            case JoinType::COUNT: {
                if (probeEmpty && !buildHasEffects) {
                    return {makeEmptyResult(*op), {}};
                }
                if (buildHasEffects) {
                    return {op, {}};
                }
                return {op, std::move(childFacts[0])};
            }
            }
            return {op, {}};
        }

        // CROSS_PRODUCT
        const auto& cp = op->constCast<LogicalCrossProduct>();
        const bool optional = isOptionalAccumulate(cp.getAccumulateType());

        // Detect uncorrelated EXISTS branch: PROJECTION [count(*) > 0] with the subquery's name.
        if (op->getChild(1)->getOperatorType() == LogicalOperatorType::PROJECTION) {
            const auto& proj = op->getChild(1)->constCast<LogicalProjection>();
            const auto& exprs = proj.getExpressionsToProject();
            if (exprs.size() == 1) {
                ctx.uncorrelatedSubqueryNames.insert(exprs[0]->getUniqueName());
            }
        }

        const bool leftEmpty = isEmptyResultOp(*op->getChild(0));
        const bool rightEmpty = isEmptyResultOp(*op->getChild(1));
        const bool leftHasEffects = subtreeHasObservableSideEffects(*op->getChild(0));
        const bool rightHasEffects = subtreeHasObservableSideEffects(*op->getChild(1));

        if (!optional) {
            if ((leftEmpty && !rightHasEffects) || (rightEmpty && !leftHasEffects)) {
                return {makeEmptyResult(*op), {}};
            }
            if (leftHasEffects || rightHasEffects) {
                return {op, {}};
            }
            childFacts[0].mergeFrom(childFacts[1]);
            return {op, std::move(childFacts[0])};
        }
        // Optional cross product emits 0 rows when left is empty, and preserves left-side facts.
        if (leftEmpty && !rightHasEffects) {
            return {makeEmptyResult(*op), {}};
        }
        if (rightHasEffects) {
            return {op, {}};
        }
        return {op, std::move(childFacts[0])};
    }

    case BoolFoldingAction::COMBINE_INTERSECT: {
        bool anyEmpty = false;
        bool anyEffects = false;
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            if (isEmptyResultOp(*op->getChild(i))) {
                anyEmpty = true;
            }
            if (subtreeHasObservableSideEffects(*op->getChild(i))) {
                anyEffects = true;
            }
        }
        if (anyEmpty && !anyEffects) {
            return {makeEmptyResult(*op), {}};
        }
        if (anyEffects) {
            return {op, {}};
        }
        for (auto i = 1u; i < childFacts.size(); ++i) {
            childFacts[0].mergeFrom(childFacts[i]);
        }
        return {op, std::move(childFacts[0])};
    }

    case BoolFoldingAction::PRESERVE_FACTS_ONLY: {
        if (childFacts.empty()) {
            return {op, {}};
        }
        return {op, std::move(childFacts[0])};
    }

    case BoolFoldingAction::COMBINE_UNION: {
        bool allEmpty = op->getNumChildren() > 0;
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            if (!isEmptyResultOp(*op->getChild(i))) {
                allEmpty = false;
                break;
            }
        }
        if (allEmpty) {
            return {makeEmptyResult(*op), {}};
        }
        return {op, {}};
    }

    case BoolFoldingAction::PASS_THROUGH_CHILD_0: {
        if (childFacts.empty()) {
            return {op, {}};
        }
        bool auxHasEffects = false;
        for (auto i = 1u; i < op->getNumChildren(); ++i) {
            if (subtreeHasObservableSideEffects(*op->getChild(i))) {
                auxHasEffects = true;
            }
        }
        if (isEmptyResultOp(*op->getChild(0)) && !auxHasEffects) {
            return {makeEmptyResult(*op), {}};
        }
        return {op, std::move(childFacts[0])};
    }
    }
    return {op, {}};
}

} // namespace

// ---------------------------------------------------------------------------
// BoolFoldingOptimizer
// ---------------------------------------------------------------------------

void BoolFoldingOptimizer::rewrite(LogicalPlan* plan) {
    SubqueryCanonContext ctx;
    auto result = visitPlan(plan->getLastOperator(), ctx);
    plan->setLastOperator(std::move(result.op));
}

} // namespace optimizer
} // namespace lbug
