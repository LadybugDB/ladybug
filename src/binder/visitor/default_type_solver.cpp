#include "binder/visitor/default_type_solver.h"

#include "binder/expression/expression_util.h"
#include "binder/query/reading_clause/bound_unwind_clause.h"
#include "common/exception/binder.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace binder {

static void resolveAnyType(Expression& expr) {
    ExpressionUtil::typeUntypedParts(expr);
    if (expr.getDataType().getLogicalTypeID() == LogicalTypeID::ANY) {
        expr.cast(LogicalType::STRING());
    }
}

void UnwindTypeSolver::visitUnwind(const BoundReadingClause& readingClause) {
    auto& unwind = readingClause.constCast<BoundUnwindClause>();
    auto& list = *unwind.getInExpr();
    auto& alias = *unwind.getOutExpr();
    if (!ExpressionUtil::hasUntypedParts(list) && !ExpressionUtil::hasUntypedParts(alias)) {
        return;
    }
    // The list takes what the reads of the alias typed, and the alias what other reads of the
    // list's value typed.
    if (ExpressionUtil::hasUntypedParts(list)) {
        list.cast(LogicalType::LIST(alias.getDataType().copy()));
    }
    const auto& elementType = ListType::getChildType(list.getDataType());
    if (alias.getDataType().containsAny()) {
        alias.cast(LogicalTypeUtils::fillAny(alias.getDataType(), elementType));
    }
    ExpressionUtil::typeUntypedParts(alias);
    if (list.getDataType().containsAny()) {
        list.cast(LogicalType::LIST(alias.getDataType().copy()));
    }
    if (alias.getDataType() != ListType::getChildType(list.getDataType())) {
        throw BinderException(std::format("{} has data type {} but its elements are read as {}.",
            list.toString(), list.getDataType().toString(), alias.getDataType().toString()));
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
