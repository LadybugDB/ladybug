#include <algorithm>

#include "binder/binder.h"
#include "binder/expression/aggregate_function_expression.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/node_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/expression_binder.h"
#include "binder/expression_visitor.h"
#include "catalog/catalog.h"
#include "common/exception/binder.h"
#include "function/aggregate/count.h"
#include "function/arithmetic/vector_arithmetic_functions.h"
#include "function/built_in_function_utils.h"
#include "function/cast/vector_cast_functions.h"
#include "function/rewrite_function.h"
#include "function/scalar_macro_function.h"
#include "function/struct/vector_struct_functions.h"
#include "function/uuid/vector_uuid_functions.h"
#include "parser/expression/parsed_expression_visitor.h"
#include "parser/expression/parsed_function_expression.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::parser;
using namespace lbug::function;
using namespace lbug::catalog;

namespace lbug {
namespace binder {

static bool containsExpressionNamed(const Expression& expression, const std::string& uniqueName) {
    if (expression.getUniqueName() == uniqueName) {
        return true;
    }
    return std::ranges::any_of(ExpressionChildrenCollector::collectChildren(expression),
        [&](const auto& child) { return containsExpressionNamed(*child, uniqueName); });
}

std::shared_ptr<Expression> ExpressionBinder::bindFunctionExpression(const ParsedExpression& expr) {
    auto funcExpr = expr.constPtrCast<ParsedFunctionExpression>();
    auto functionName = funcExpr->getNormalizedFunctionName();
    auto transaction = transaction::Transaction::Get(*context);
    auto catalog = Catalog::Get(*context);
    auto entry = catalog->getFunctionEntry(transaction, functionName);
    switch (entry->getType()) {
    case CatalogEntryType::SCALAR_FUNCTION_ENTRY:
        return bindScalarFunctionExpression(expr, functionName);
    case CatalogEntryType::REWRITE_FUNCTION_ENTRY:
        return bindRewriteFunctionExpression(expr);
    case CatalogEntryType::AGGREGATE_FUNCTION_ENTRY:
        return bindAggregateFunctionExpression(expr, functionName, funcExpr->getIsDistinct());
    case CatalogEntryType::SCALAR_MACRO_ENTRY:
        return bindMacroExpression(expr, functionName);
    default:
        throw BinderException(
            std::format("{} is a {}. Scalar function, aggregate function or macro was expected. ",
                functionName, CatalogEntryTypeUtils::toString(entry->getType())));
    }
}

std::shared_ptr<Expression> ExpressionBinder::bindScalarFunctionExpression(
    const ParsedExpression& parsedExpression, const std::string& functionName) {
    expression_vector children;
    for (auto i = 0u; i < parsedExpression.getNumChildren(); ++i) {
        auto expr = bindExpression(*parsedExpression.getChild(i));
        if (parsedExpression.getChild(i)->hasAlias()) {
            expr->setAlias(parsedExpression.getChild(i)->getAlias());
        }
        children.push_back(expr);
    }
    return bindScalarFunctionExpression(children, functionName,
        parsedExpression.constCast<ParsedFunctionExpression>().getOptionalArguments());
}

static std::vector<LogicalType> getTypes(const expression_vector& exprs) {
    std::vector<LogicalType> result;
    for (auto& expr : exprs) {
        result.push_back(expr->getDataType().copy());
    }
    return result;
}

static void typeUntypedParts(const expression_vector& children) {
    for (auto& child : children) {
        ExpressionUtil::typeUntypedParts(*child);
    }
}

// The field read from a STRUCT is not counted: its own reader may still type it.
static bool hasUntypedParts(const expression_vector& children, const std::string& functionName) {
    return functionName != StructExtractFunctions::name &&
           std::any_of(children.begin(), children.end(),
               [](const auto& child) { return ExpressionUtil::hasUntypedParts(*child); });
}

std::shared_ptr<Expression> ExpressionBinder::bindScalarFunctionExpression(
    const expression_vector& children, const std::string& functionName,
    std::vector<std::string> optionalArguments) {
    auto catalog = Catalog::Get(*context);
    auto transaction = transaction::Transaction::Get(*context);
    auto bindAgain = hasUntypedParts(children, functionName);
    auto childrenTypes = getTypes(children);

    auto entry = catalog->getFunctionEntry(transaction, functionName);

    auto function = BuiltInFunctionsUtils::matchFunction(functionName, childrenTypes,
        entry->ptrCast<FunctionCatalogEntry>())
                        ->ptrCast<ScalarFunction>()
                        ->copy();
    if (children.size() == 2 && children[1]->expressionType == ExpressionType::LAMBDA) {
        if (!function->isListLambda) {
            throw BinderException(std::format("{} does not support lambda input.", functionName));
        }
        // The lambda is bound once, on the element type the LIST has here.
        typeUntypedParts(children);
        bindAgain = false;
        bindLambdaExpression(*children[0], *children[1]);
    }
    expression_vector childrenAfterCast;
    std::unique_ptr<FunctionBindData> bindData;
    auto bindInput = ScalarBindFuncInput{children, function.get(), context, optionalArguments};
    if (functionName == CastAnyFunction::name) {
        bindData = function->bindFunc(bindInput);
        if (bindData == nullptr) { // No need to cast.
            // TODO(Xiyang): We should return a deep copy otherwise the same expression might
            // appear in the final projection list repeatedly.
            // E.g. RETURN cast([NULL], "INT64[1][]"), cast([NULL], "INT64[1][][]")
            return children[0];
        }
        auto childAfterCast = children[0];
        if (children[0]->getDataType().getLogicalTypeID() == LogicalTypeID::ANY) {
            childAfterCast = implicitCastIfNecessary(children[0], LogicalType::STRING());
        }
        childrenAfterCast.push_back(std::move(childAfterCast));
    } else {
        if (function->bindFunc) {
            bindData = function->bindFunc(bindInput);
        } else {
            bindData = std::make_unique<FunctionBindData>(LogicalType(function->returnTypeID));
        }
        if (!bindData->paramTypes.empty()) {
            for (auto i = 0u; i < children.size(); ++i) {
                childrenAfterCast.push_back(
                    implicitCastIfNecessary(children[i], bindData->paramTypes[i]));
            }
        } else {
            for (auto i = 0u; i < children.size(); ++i) {
                auto id = function->isVarLength ? function->parameterTypeIDs[0] :
                                                  function->parameterTypeIDs[i];
                auto type = LogicalType(id);
                childrenAfterCast.push_back(implicitCastIfNecessary(children[i], type));
            }
        }
    }
    if (bindAgain) {
        // The casts above typed what the function asks for. What is still untyped takes STRING,
        // and the function is bound on the types its arguments have then. No argument has an
        // untyped part after that, so the function is bound twice at most.
        typeUntypedParts(children);
        return bindScalarFunctionExpression(children, functionName, std::move(optionalArguments));
    }
    auto uniqueExpressionName =
        ScalarFunctionExpression::getUniqueName(function->name, childrenAfterCast);
    // Each call of a random function produces its own values, so two calls with the same
    // arguments must not share a name and with it one evaluated column.
    if (function->name == function::RandFunction::name ||
        function->name == function::GenRandomUUIDFunction::name) {
        uniqueExpressionName = binder->getUniqueExpressionName(uniqueExpressionName);
    }
    auto result =
        std::make_shared<ScalarFunctionExpression>(ExpressionType::FUNCTION, std::move(function),
            std::move(bindData), std::move(childrenAfterCast), uniqueExpressionName);
    if (ExpressionUtil::isUntypedFieldRead(*result)) {
        untypedFieldReads.push_back(result);
    }
    return result;
}

std::shared_ptr<Expression> ExpressionBinder::bindRewriteFunctionExpression(
    const ParsedExpression& expr) {
    auto& funcExpr = expr.constCast<ParsedFunctionExpression>();
    expression_vector children;
    for (auto i = 0u; i < expr.getNumChildren(); ++i) {
        children.push_back(bindExpression(*expr.getChild(i)));
    }
    auto childrenTypes = getTypes(children);
    auto functionName = funcExpr.getNormalizedFunctionName();
    auto transaction = transaction::Transaction::Get(*context);
    auto entry = Catalog::Get(*context)->getFunctionEntry(transaction, functionName);
    auto match = BuiltInFunctionsUtils::matchFunction(functionName, childrenTypes,
        entry->ptrCast<FunctionCatalogEntry>());
    auto function = match->constPtrCast<RewriteFunction>();
    DASSERT(function->rewriteFunc != nullptr);
    auto input = RewriteFunctionBindInput(context, this, children, functionName);
    return function->rewriteFunc(input);
}

// A primary key enforced by the table's primary-key index is unique, never null, and null exactly
// when the node is unbound, so COUNT over it equals COUNT over the internal ID. Counting the
// internal ID keeps the planner from scanning the node table only to read the key.
static std::shared_ptr<Expression> rewritePrimaryKeyToInternalID(const Expression& expr,
    const BinderScope& scope, main::ClientContext* context) {
    if (expr.expressionType != ExpressionType::PROPERTY) {
        return nullptr;
    }
    auto& property = expr.constCast<PropertyExpression>();
    if (!property.isSingleLabel() || !property.isPrimaryKey() ||
        !scope.contains(property.getRawVariableName())) {
        return nullptr;
    }
    auto variable = scope.getExpression(property.getRawVariableName());
    if (!ExpressionUtil::isNodePattern(*variable) ||
        variable->getUniqueName() != property.getVariableName()) {
        return nullptr;
    }
    auto& node = variable->constCast<NodeExpression>();
    if (node.getNumEntries() != 1) {
        return nullptr;
    }
    auto* entry = node.getEntry(0);
    if (entry->getTableID() != property.getSingleTableID()) {
        return nullptr;
    }
    // Attached tables and partition children keep the property, and so do Icebug-disk and Arrow
    // tables, whose default hash index does not enforce the key of their files.
    auto* table = storage::StorageManager::tryGetNativeNodeTable(*context, *entry);
    if (table == nullptr ||
        table->tryGetPrimaryKeyIndex(transaction::Transaction::Get(*context)) == nullptr) {
        return nullptr;
    }
    // The alias keeps the key in the aggregate's text, which names an unaliased result column.
    std::shared_ptr<Expression> internalID = node.getInternalID()->copy();
    internalID->setAlias(property.toString());
    return internalID;
}

std::shared_ptr<Expression> ExpressionBinder::bindAggregateFunctionExpression(
    const ParsedExpression& parsedExpression, const std::string& functionName, bool isDistinct) {
    std::vector<LogicalType> childrenTypes;
    expression_vector children;
    for (auto i = 0u; i < parsedExpression.getNumChildren(); ++i) {
        auto child = bindExpression(*parsedExpression.getChild(i));
        if (functionName == CountFunction::name) {
            if (auto internalID = rewritePrimaryKeyToInternalID(*child, binder->scope, context)) {
                child = std::move(internalID);
            }
        }
        ExpressionUtil::typeUntypedParts(*child);
        childrenTypes.push_back(child->dataType.copy());
        children.push_back(std::move(child));
    }
    auto transaction = transaction::Transaction::Get(*context);
    auto entry = Catalog::Get(*context)->getFunctionEntry(transaction, functionName);
    auto function = BuiltInFunctionsUtils::matchAggregateFunction(functionName, childrenTypes,
        isDistinct, entry->ptrCast<FunctionCatalogEntry>())
                        ->copy();
    if (function.paramRewriteFunc) {
        function.paramRewriteFunc(children);
    }
    auto uniqueExpressionName =
        AggregateFunctionExpression::getUniqueName(function.name, children, function.isDistinct);
    if (children.empty()) {
        uniqueExpressionName = binder->getUniqueExpressionName(uniqueExpressionName);
    } else if (config.bindingProjectionList &&
               std::ranges::any_of(binder->scope.getExpressions(), [&](const auto& expr) {
                   return containsExpressionNamed(*expr, uniqueExpressionName);
               })) {
        // The name is structural, so this aggregate would share it, and its column, with the
        // earlier clause's result, e.g. the group key c in WITH x, count(x) AS c RETURN c,
        // count(x), or count(x) inside c in WITH x, count(x) + x AS c RETURN c, count(x) + x.
        auto [entry, isNew] = config.projectionAggregateNames.try_emplace(uniqueExpressionName);
        if (isNew) {
            entry->second = binder->getUniqueExpressionName(uniqueExpressionName);
        }
        uniqueExpressionName = entry->second;
    }
    // A NODE value can also be a variable or a function result, which have no tables.
    if (functionName == CollectFunction::name && ExpressionUtil::isNodePattern(*children[0])) {
        auto& node = children[0]->constCast<NodeExpression>();
        binder->scope.memorizeTableEntries(uniqueExpressionName, node.getEntries());
    }
    std::unique_ptr<FunctionBindData> bindData;
    if (function.bindFunc) {
        auto bindInput = ScalarBindFuncInput{children, &function, context,
            std::vector<std::string>{} /* optionalParams */};
        bindData = function.bindFunc(bindInput);
    } else {
        bindData = std::make_unique<FunctionBindData>(LogicalType(function.returnTypeID));
    }
    return std::make_shared<AggregateFunctionExpression>(std::move(function), std::move(bindData),
        std::move(children), uniqueExpressionName);
}

std::shared_ptr<Expression> ExpressionBinder::bindMacroExpression(
    const ParsedExpression& parsedExpression, const std::string& macroName) {
    auto transaction = transaction::Transaction::Get(*context);
    auto scalarMacroFunction =
        Catalog::Get(*context)->getScalarMacroFunction(transaction, macroName);
    auto macroExpr = scalarMacroFunction->expression->copy();
    auto parameterVals = scalarMacroFunction->getDefaultParameterVals();
    auto& parsedFuncExpr = parsedExpression.constCast<ParsedFunctionExpression>();
    auto positionalArgs = scalarMacroFunction->getPositionalArgs();
    if (parsedFuncExpr.getNumChildren() > scalarMacroFunction->getNumArgs() ||
        parsedFuncExpr.getNumChildren() < positionalArgs.size()) {
        throw BinderException{"Invalid number of arguments for macro " + macroName + "."};
    }
    // Bind positional arguments.
    for (auto i = 0u; i < positionalArgs.size(); i++) {
        parameterVals[positionalArgs[i]] = parsedFuncExpr.getChild(i);
    }
    // Bind arguments with default values.
    for (auto i = positionalArgs.size(); i < parsedFuncExpr.getNumChildren(); i++) {
        auto parameterName =
            scalarMacroFunction->getDefaultParameterName(i - positionalArgs.size());
        parameterVals[parameterName] = parsedFuncExpr.getChild(i);
    }
    auto replacer = MacroParameterReplacer(parameterVals);
    return bindExpression(*replacer.replace(std::move(macroExpr)));
}

} // namespace binder
} // namespace lbug
