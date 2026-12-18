#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/node_expression.h"
#include "binder/expression/path_expression.h"
#include "binder/query/reading_clause/bound_match_clause.h"
#include "common/exception/binder.h"
#include "function/list/vector_list_functions.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "parser/query/reading_clause/match_clause.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::parser;

namespace lbug {
namespace binder {

static void collectHintPattern(const BoundJoinHintNode& node, binder::expression_set& set) {
    if (node.isLeaf()) {
        set.insert(node.nodeOrRel);
        return;
    }
    for (auto& child : node.children) {
        collectHintPattern(*child, set);
    }
}

static void validateHintCompleteness(const BoundJoinHintNode& root, const QueryGraph& queryGraph) {
    binder::expression_set set;
    collectHintPattern(root, set);
    for (auto& nodeOrRel : queryGraph.getAllPatterns()) {
        if (nodeOrRel->getVariableName().empty()) {
            throw BinderException(
                "Cannot hint join order in a match patter with anonymous node or relationship.");
        }
        if (!set.contains(nodeOrRel)) {
            throw BinderException(
                std::format("Cannot find {} in join hint.", nodeOrRel->toString()));
        }
    }
}

static bool isAnyGraphNodePattern(const NodeOrRelExpression& pattern,
    main::ClientContext* context) {
    if (!ExpressionUtil::isNodePattern(pattern) || pattern.getNumEntries() != 1) {
        return false;
    }
    auto transaction = transaction::Transaction::Get(*context);
    auto useInternal = context->useInternalCatalogEntry();
    auto defaultGraphCatalog = main::DatabaseManager::Get(*context)->getDefaultGraphCatalog();
    if (defaultGraphCatalog == nullptr ||
        !defaultGraphCatalog->containsTable(transaction, "_nodes", useInternal)) {
        return false;
    }
    return pattern.getEntry(0)->getTableID() ==
           defaultGraphCatalog->getTableCatalogEntry(transaction, "_nodes", useInternal)
               ->getTableID();
}

std::unique_ptr<BoundReadingClause> Binder::bindMatchClause(const ReadingClause& readingClause) {
    auto& matchClause = readingClause.constCast<MatchClause>();
    auto isOptional = matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH;
    auto scopeBeforeClause = isOptional ? scope.copy() : BinderScope{};
    auto boundGraphPattern = bindGraphPattern(matchClause.getPatternElementsRef(), isOptional);
    if (matchClause.hasWherePredicate()) {
        boundGraphPattern.where = bindWhereExpression(*matchClause.getWherePredicate());
    }
    rewriteMatchPattern(boundGraphPattern);
    auto boundMatch = std::make_unique<BoundMatchClause>(
        std::move(boundGraphPattern.queryGraphCollection), matchClause.getMatchClauseType());
    if (matchClause.hasHint()) {
        boundMatch->setHint(
            bindJoinHint(*boundMatch->getQueryGraphCollection(), *matchClause.getHint()));
    }
    boundMatch->setPredicate(boundGraphPattern.where);
    if (isOptional) {
        boundMatch->setMatchedFlag(
            bindMatchedFlag(matchClause.getPatternElementsRef(), scopeBeforeClause));
    }
    return boundMatch;
}

// A node that UNWIND takes out of a list is in scope as a variable, and the node a pattern binds
// to that name is kept as its replacement.
bool Binder::isBoundBefore(const Expression& pattern, const BinderScope& scopeBeforeClause) const {
    if (scopeBeforeClause.contains(pattern)) {
        return true;
    }
    if (!ExpressionUtil::isNodePattern(pattern)) {
        return false;
    }
    auto name = pattern.constCast<NodeExpression>().getVariableName();
    return scopeBeforeClause.contains(name) && scope.hasNodeReplacement(name) &&
           scope.getNodeReplacement(name).get() == &pattern;
}

// On the rows an OPTIONAL MATCH pads, its path variables are NULL. A path gets that from a node or
// rel the clause binds, which the padding nulls, but a path that is only a node bound before the
// clause has none. Such a path is replaced in scope by one that also reads a flag, which the
// clause's leg sets to TRUE and the padding nulls. The clause's WHERE keeps the plain path: it is
// bound before the replacement and only sees matched rows.
std::shared_ptr<Expression> Binder::bindMatchedFlag(
    const std::vector<PatternElement>& patternElements, const BinderScope& scopeBeforeClause) {
    std::shared_ptr<Expression> flag;
    for (auto& patternElement : patternElements) {
        if (!patternElement.hasPathName()) {
            continue;
        }
        auto pathName = patternElement.getPathName();
        auto pathExpr = scope.getExpression(pathName);
        // A name bound before the clause, or to a node of the clause, does not name its path.
        if (pathExpr->expressionType != ExpressionType::PATH ||
            scopeBeforeClause.contains(*pathExpr)) {
            continue;
        }
        auto& path = pathExpr->constCast<PathExpression>();
        if (path.getNumChildren() != 1 || !isBoundBefore(*path.getChild(0), scopeBeforeClause)) {
            continue;
        }
        if (flag == nullptr) {
            flag = expressionBinder.createVariableExpression(LogicalType::BOOL(),
                std::string("__matched"));
        }
        auto flaggedPath = std::make_shared<PathExpression>(path.getDataType().copy(),
            getUniqueExpressionName(pathName), pathName, path.getNodeType().copy(),
            path.getRelType().copy(), expression_vector{path.getChild(0), flag});
        flaggedPath->setOptional();
        flaggedPath->setAlias(pathName);
        replaceExpressionInScope(pathName, pathName, std::move(flaggedPath));
    }
    return flag;
}

std::shared_ptr<BoundJoinHintNode> Binder::bindJoinHint(
    const QueryGraphCollection& queryGraphCollection, const JoinHintNode& joinHintNode) {
    if (queryGraphCollection.getNumQueryGraphs() > 1) {
        throw BinderException("Join hint on disconnected match pattern is not supported.");
    }
    auto hint = bindJoinNode(joinHintNode);
    validateHintCompleteness(*hint, *queryGraphCollection.getQueryGraph(0));
    return hint;
}

std::shared_ptr<BoundJoinHintNode> Binder::bindJoinNode(const JoinHintNode& joinHintNode) {
    if (joinHintNode.isLeaf()) {
        std::shared_ptr<Expression> pattern = nullptr;
        if (scope.contains(joinHintNode.variableName)) {
            pattern = scope.getExpression(joinHintNode.variableName);
        }
        if (pattern == nullptr || pattern->expressionType != ExpressionType::PATTERN) {
            throw BinderException(std::format("Cannot bind {} to a node or relationship pattern",
                joinHintNode.variableName));
        }
        return std::make_shared<BoundJoinHintNode>(std::move(pattern));
    }
    auto node = std::make_shared<BoundJoinHintNode>();
    for (auto& child : joinHintNode.children) {
        node->addChild(bindJoinNode(*child));
    }
    return node;
}

void Binder::rewriteMatchPattern(BoundGraphPattern& boundGraphPattern) {
    // Rewrite self loop edge
    // e.g. rewrite (a)-[e]->(a) as [a]-[e]->(b) WHERE id(a) = id(b)
    expression_vector selfLoopEdgePredicates;
    auto& graphCollection = boundGraphPattern.queryGraphCollection;
    for (auto i = 0u; i < graphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = graphCollection.getQueryGraphUnsafe(i);
        for (auto& queryRel : queryGraph->getQueryRels()) {
            if (!queryRel->isSelfLoop()) {
                continue;
            }
            auto src = queryRel->getSrcNode();
            auto dst = queryRel->getDstNode();
            auto newDst = createQueryNode(dst->getVariableName(), dst->getEntries());
            queryGraph->addQueryNode(newDst);
            queryRel->setDstNode(newDst);
            auto predicate = expressionBinder.createEqualityComparisonExpression(
                src->getInternalID(), newDst->getInternalID());
            selfLoopEdgePredicates.push_back(std::move(predicate));
        }
    }
    auto where = boundGraphPattern.where;
    for (auto& predicate : selfLoopEdgePredicates) {
        where = expressionBinder.combineBooleanExpressions(ExpressionType::AND, predicate, where);
    }
    // Rewrite key value pairs in MATCH clause as predicate
    for (auto i = 0u; i < graphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = graphCollection.getQueryGraphUnsafe(i);
        for (auto& pattern : queryGraph->getAllPatterns()) {
            // In ANY graphs, labels are materialized in _nodes.label as STRING[].
            // A node pattern like (n:A:B) should require all labels to be present.
            if (isAnyGraphNodePattern(*pattern, clientContext)) {
                const auto& labels = pattern->constCast<NodeExpression>().getOriginalLabels();
                if (!labels.empty()) {
                    auto labelExpr =
                        expressionBinder.bindNodeOrRelPropertyExpression(*pattern, "label");
                    for (const auto& label : labels) {
                        auto containsExpr = expressionBinder.bindScalarFunctionExpression(
                            {labelExpr, expressionBinder.createLiteralExpression(label)},
                            function::ListContainsFunction::name);
                        where = expressionBinder.combineBooleanExpressions(ExpressionType::AND,
                            containsExpr, where);
                    }
                }
            }
            for (auto& [propertyName, rhs] : pattern->getPropertyDataExprRef()) {
                auto propertyExpr =
                    expressionBinder.bindNodeOrRelPropertyExpression(*pattern, propertyName);
                auto predicate =
                    expressionBinder.createEqualityComparisonExpression(propertyExpr, rhs);
                where = expressionBinder.combineBooleanExpressions(ExpressionType::AND, predicate,
                    where);
            }
        }
    }
    boundGraphPattern.where = std::move(where);
}

} // namespace binder
} // namespace lbug
