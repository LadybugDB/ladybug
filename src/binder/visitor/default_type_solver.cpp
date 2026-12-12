#include "binder/visitor/default_type_solver.h"

#include "binder/expression/expression_util.h"

using namespace lbug::common;

namespace lbug {
namespace binder {

static void resolveAnyType(Expression& expr) {
    ExpressionUtil::typeUntypedParts(expr);
    if (expr.getDataType().getLogicalTypeID() == LogicalTypeID::ANY) {
        expr.cast(LogicalType::STRING());
    }
}

void DefaultTypeSolver::visitProjectionBody(const BoundProjectionBody& projectionBody) {
    for (auto& expr : projectionBody.getProjectionExpressions()) {
        resolveAnyType(*expr);
    }
    for (auto& expr : projectionBody.getOrderByExpressions()) {
        resolveAnyType(*expr);
    }
}

} // namespace binder
} // namespace lbug
