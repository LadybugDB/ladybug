#include "function/list/functions/list_sort_function.h"

#include "common/exception/binder.h"
#include "common/exception/runtime.h"
#include "common/type_utils.h"
#include "function/list/functions/list_reverse_sort_function.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

template<typename T>
static scalar_func_exec_t getListSortExecFunction(const binder::expression_vector& arguments) {
    scalar_func_exec_t func;
    if (arguments.size() == 1) {
        func = ScalarFunction::UnaryExecNestedTypeFunction<list_entry_t, list_entry_t, T>;
    } else if (arguments.size() == 2) {
        func =
            ScalarFunction::BinaryExecListStructFunction<list_entry_t, string_t, list_entry_t, T>;
    } else if (arguments.size() == 3) {
        func = ScalarFunction::TernaryExecListStructFunction<list_entry_t, string_t, string_t,
            list_entry_t, T>;
    } else {
        throw RuntimeException("Invalid number of arguments");
    }
    return func;
}

// The list keeps its own type; the sort and null order arguments are cast to STRING.
static std::unique_ptr<FunctionBindData> getSortBindData(
    const binder::expression_vector& arguments) {
    logical_type_vec_t paramTypes;
    paramTypes.push_back(arguments[0]->getDataType().copy());
    for (auto i = 1u; i < arguments.size(); ++i) {
        paramTypes.push_back(LogicalType::STRING());
    }
    return std::make_unique<FunctionBindData>(std::move(paramTypes),
        arguments[0]->getDataType().copy());
}

static std::unique_ptr<FunctionBindData> ListSortBindFunc(ScalarBindFuncInput input) {
    auto scalarFunction = input.definition->ptrCast<ScalarFunction>();
    const auto& argType = input.arguments[0]->dataType;
    if (argType.getLogicalTypeID() == common::LogicalTypeID::ANY) {
        throw BinderException(std::format("Cannot resolve recursive data type for expression {}",
            input.arguments[0]->toString()));
    }
    if (argType.getPhysicalType() != PhysicalTypeID::LIST &&
        argType.getPhysicalType() != PhysicalTypeID::ARRAY) {
        throw BinderException(std::format("Unsupported data type for {}: {}",
            input.definition->name, LogicalTypeUtils::toString(argType.getLogicalTypeID())));
    }
    const auto& childType = ListType::getChildType(argType);
    if (childType.getLogicalTypeID() == LogicalTypeID::ANY) {
        throw BinderException(std::format("Unsupported inner data type for {}: {}",
            input.definition->name, LogicalTypeUtils::toString(childType.getLogicalTypeID())));
    }
    common::TypeUtils::visit(
        childType.getPhysicalType(),
        [&input, &scalarFunction]<ComparableTypes T>(T) {
            scalarFunction->execFunc = getListSortExecFunction<ListSort<T>>(input.arguments);
        },
        [&input, &childType](auto) {
            throw BinderException(std::format("{} does not support nested element type: {}",
                input.definition->name, LogicalTypeUtils::toString(childType.getLogicalTypeID())));
        });
    return getSortBindData(input.arguments);
}

static std::unique_ptr<FunctionBindData> ListReverseSortBindFunc(const ScalarBindFuncInput& input) {
    auto scalarFunction = input.definition->ptrCast<ScalarFunction>();
    const auto& argType = input.arguments[0]->dataType;
    if (argType.getLogicalTypeID() == common::LogicalTypeID::ANY) {
        throw BinderException(std::format("Cannot resolve recursive data type for expression {}",
            input.arguments[0]->toString()));
    }
    if (argType.getPhysicalType() != PhysicalTypeID::LIST &&
        argType.getPhysicalType() != PhysicalTypeID::ARRAY) {
        throw BinderException(std::format("Unsupported data type for {}: {}",
            input.definition->name, LogicalTypeUtils::toString(argType.getLogicalTypeID())));
    }
    const auto& childType = ListType::getChildType(argType);
    if (childType.getLogicalTypeID() == LogicalTypeID::ANY) {
        throw BinderException(std::format("Unsupported inner data type for {}: {}",
            input.definition->name, LogicalTypeUtils::toString(childType.getLogicalTypeID())));
    }
    common::TypeUtils::visit(
        childType.getPhysicalType(),
        [&input, &scalarFunction]<ComparableTypes T>(T) {
            scalarFunction->execFunc = getListSortExecFunction<ListReverseSort<T>>(input.arguments);
        },
        [&input, &childType](auto) {
            throw BinderException(std::format("{} does not support nested element type: {}",
                input.definition->name, LogicalTypeUtils::toString(childType.getLogicalTypeID())));
        });
    return getSortBindData(input.arguments);
}

function_set ListSortFunction::getFunctionSet() {
    function_set result;
    std::unique_ptr<ScalarFunction> func;
    func = std::make_unique<ScalarFunction>(name, std::vector<LogicalTypeID>{LogicalTypeID::LIST},
        LogicalTypeID::LIST);
    func->bindFunc = ListSortBindFunc;
    result.push_back(std::move(func));
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::STRING},
        LogicalTypeID::LIST);
    func->bindFunc = ListSortBindFunc;
    result.push_back(std::move(func));
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::STRING,
            LogicalTypeID::STRING},
        LogicalTypeID::LIST);
    func->bindFunc = ListSortBindFunc;
    result.push_back(std::move(func));
    return result;
}

function_set ListReverseSortFunction::getFunctionSet() {
    function_set result;
    std::unique_ptr<ScalarFunction> func;
    func = std::make_unique<ScalarFunction>(name, std::vector<LogicalTypeID>{LogicalTypeID::LIST},
        LogicalTypeID::LIST);
    func->bindFunc = ListReverseSortBindFunc;
    result.push_back(std::move(func));
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::STRING},
        LogicalTypeID::LIST);
    func->bindFunc = ListReverseSortBindFunc;
    result.push_back(std::move(func));
    return result;
}

} // namespace function
} // namespace lbug
