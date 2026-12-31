#pragma once

#include "binder/expression/expression.h"
#include "binder/expression/node_expression.h"
#include "bound_reading_clause.h"

namespace lbug {
namespace binder {

class BoundUnwindClause final : public BoundReadingClause {
public:
    BoundUnwindClause(std::shared_ptr<Expression> inExpr, std::shared_ptr<Expression> outExpr,
        std::shared_ptr<NodeExpression> node)
        : BoundReadingClause{common::ClauseType::UNWIND}, inExpr{std::move(inExpr)},
          outExpr{std::move(outExpr)}, node{std::move(node)} {}

    std::shared_ptr<Expression> getInExpr() const { return inExpr; }
    std::shared_ptr<Expression> getOutExpr() const { return outExpr; }
    // The node a pattern binds to the alias if the list is a collected list of nodes, or nullptr.
    const std::shared_ptr<NodeExpression>& getNode() const { return node; }
    std::shared_ptr<Expression> getIDExpr() const {
        return node == nullptr ? nullptr : node->getInternalID();
    }

private:
    std::shared_ptr<Expression> inExpr;
    std::shared_ptr<Expression> outExpr;
    std::shared_ptr<NodeExpression> node;
};

} // namespace binder
} // namespace lbug
