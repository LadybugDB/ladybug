#include <unordered_set>

#include "binder/binder.h"
#include "binder/expression/case_expression.h"
#include "binder/expression/expression_util.h"
#include "binder/query/return_with_clause/bound_return_clause.h"
#include "binder/query/return_with_clause/bound_with_clause.h"
#include "common/exception/binder.h"
#include "parser/query/regular_query.h"

using namespace lbug::common;
using namespace lbug::parser;

namespace lbug {
namespace binder {

void validateUnionColumnsOfTheSameType(
    const std::vector<NormalizedSingleQuery>& normalizedSingleQueries) {
    if (normalizedSingleQueries.size() <= 1) {
        return;
    }
    auto columns = normalizedSingleQueries[0].getStatementResult()->getColumns();
    for (auto i = 1u; i < normalizedSingleQueries.size(); i++) {
        auto otherColumns = normalizedSingleQueries[i].getStatementResult()->getColumns();
        if (columns.size() != otherColumns.size()) {
            throw BinderException("The number of columns to union/union all must be the same.");
        }
        // Check whether the dataTypes in union expressions are exactly the same in each single
        // query.
        for (auto j = 0u; j < columns.size(); j++) {
            ExpressionUtil::validateDataType(*otherColumns[j], columns[j]->getDataType());
        }
    }
}

void validateIsAllUnionOrUnionAll(const BoundRegularQuery& regularQuery) {
    auto unionAllExpressionCounter = 0u;
    for (auto i = 0u; i < regularQuery.getNumSingleQueries() - 1; i++) {
        unionAllExpressionCounter += regularQuery.getIsUnionAll(i);
    }
    if ((0 < unionAllExpressionCounter) &&
        (unionAllExpressionCounter < regularQuery.getNumSingleQueries() - 1)) {
        throw BinderException("Union and union all can not be used together.");
    }
}

std::unique_ptr<BoundRegularQuery> Binder::bindQuery(const Statement& statement) {
    auto& regularQuery = statement.constCast<RegularQuery>();
    std::vector<NormalizedSingleQuery> normalizedSingleQueries;
    for (auto i = 0u; i < regularQuery.getNumSingleQueries(); i++) {
        // Don't clear scope within bindSingleQuery() yet because it is also used for subquery
        // binding.
        scope.clear();
        normalizedSingleQueries.push_back(bindSingleQuery(*regularQuery.getSingleQuery(i)));
    }
    validateUnionColumnsOfTheSameType(normalizedSingleQueries);
    DASSERT(!normalizedSingleQueries.empty());
    auto boundRegularQuery = std::make_unique<BoundRegularQuery>(regularQuery.getIsUnionAll(),
        normalizedSingleQueries[0].getStatementResult()->copy());
    for (auto& normalizedSingleQuery : normalizedSingleQueries) {
        boundRegularQuery->addSingleQuery(std::move(normalizedSingleQuery));
    }
    validateIsAllUnionOrUnionAll(*boundRegularQuery);
    return boundRegularQuery;
}

// A union reads every branch by column position into the columns of its first branch, where
// items with one name share a column. A repeated item of that branch gets a column of its own
// from a CASE without alternatives. The CASE copies the item's type, so this runs once binding
// has typed the statement.
// The projection after an aggregation evaluates the CASE, so the group keys stay as they are.
void Binder::separateRepeatedUnionItems(BoundRegularQuery& regularQuery) {
    if (regularQuery.getNumSingleQueries() < 2) {
        return;
    }
    auto& firstQuery = *regularQuery.getSingleQueryUnsafe(0);
    auto columns = firstQuery.getStatementResult()->getColumns();
    if (columns.empty()) {
        return;
    }
    auto columnNames = firstQuery.getStatementResult()->getColumnNames();
    auto& projectionBody = *firstQuery.getQueryPartUnsafe(firstQuery.getNumQueryParts() - 1)
                                ->getProjectionBodyUnsafe();
    // bindReturnClause builds the projection and the result columns from one list, and may append
    // the IDs of unwound nodes for ORDER BY. No rewriter replaces the expressions of that list.
    auto projectionExprs = projectionBody.getProjectionExpressions();
    DASSERT(projectionExprs.size() >= columns.size());
    std::unordered_set<std::string> names;
    auto separated = false;
    for (auto i = 0u; i < columns.size(); ++i) {
        DASSERT(projectionExprs[i] == columns[i]);
        if (names.insert(columns[i]->getUniqueName()).second) {
            continue;
        }
        auto item = std::make_shared<CaseExpression>(columns[i]->getDataType().copy(), columns[i],
            getUniqueExpressionName(columnNames[i]));
        item->setAlias(columnNames[i]);
        columns[i] = item;
        projectionExprs[i] = std::move(item);
        separated = true;
    }
    if (!separated) {
        return;
    }
    projectionBody.setProjectionExpressions(std::move(projectionExprs));
    firstQuery.setStatementResult(BoundStatementResult(columns, columnNames));
    *regularQuery.getStatementResultUnsafe() = BoundStatementResult(columns, columnNames);
}

NormalizedSingleQuery Binder::bindSingleQuery(const SingleQuery& singleQuery) {
    auto normalizedSingleQuery = NormalizedSingleQuery();
    const auto numParts = singleQuery.getNumQueryParts();
    std::vector<bool> hasSubsequentUpdate(numParts, false);
    bool seenUpdateAfter = singleQuery.getNumUpdatingClauses() > 0;
    for (auto i = numParts; i > 0; --i) {
        hasSubsequentUpdate[i - 1] = seenUpdateAfter;
        seenUpdateAfter =
            seenUpdateAfter || singleQuery.getQueryPart(i - 1)->getNumUpdatingClauses() > 0;
    }
    for (auto i = 0u; i < numParts; ++i) {
        normalizedSingleQuery.appendQueryPart(
            bindQueryPart(*singleQuery.getQueryPart(i), hasSubsequentUpdate[i]));
    }
    auto lastQueryPart = NormalizedQueryPart();
    for (auto i = 0u; i < singleQuery.getNumReadingClauses(); i++) {
        lastQueryPart.addReadingClause(bindReadingClause(*singleQuery.getReadingClause(i)));
    }
    for (auto i = 0u; i < singleQuery.getNumUpdatingClauses(); ++i) {
        lastQueryPart.addUpdatingClause(bindUpdatingClause(*singleQuery.getUpdatingClause(i)));
    }
    auto statementResult = BoundStatementResult();
    if (singleQuery.hasReturnClause()) {
        auto boundReturnClause = bindReturnClause(*singleQuery.getReturnClause());
        lastQueryPart.setProjectionBody(boundReturnClause.getProjectionBody()->copy());
        statementResult = boundReturnClause.getStatementResult()->copy();
    } else {
        statementResult = BoundStatementResult::createEmptyResult();
    }
    normalizedSingleQuery.appendQueryPart(std::move(lastQueryPart));
    normalizedSingleQuery.setStatementResult(std::move(statementResult));
    return normalizedSingleQuery;
}

NormalizedQueryPart Binder::bindQueryPart(const QueryPart& queryPart, bool hasSubsequentUpdate) {
    auto normalizedQueryPart = NormalizedQueryPart();
    for (auto i = 0u; i < queryPart.getNumReadingClauses(); i++) {
        normalizedQueryPart.addReadingClause(bindReadingClause(*queryPart.getReadingClause(i)));
    }
    for (auto i = 0u; i < queryPart.getNumUpdatingClauses(); ++i) {
        normalizedQueryPart.addUpdatingClause(bindUpdatingClause(*queryPart.getUpdatingClause(i)));
    }
    auto boundWithClause = bindWithClause(*queryPart.getWithClause(), hasSubsequentUpdate);
    normalizedQueryPart.setProjectionBody(boundWithClause.getProjectionBody()->copy());
    if (boundWithClause.hasWhereExpression()) {
        normalizedQueryPart.setProjectionBodyPredicate(boundWithClause.getWhereExpression());
    }
    return normalizedQueryPart;
}

} // namespace binder
} // namespace lbug
