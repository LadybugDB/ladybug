#include "function/list/functions/list_position_function.h"

#include "common/type_utils.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"

using namespace lbug::common;

namespace lbug {
namespace function {

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    auto scalarFunction = input.definition->ptrCast<ScalarFunction>();
    auto listType = input.arguments[0]->getDataType().copy();
    auto elemType = input.arguments[1]->getDataType().copy();
    if (listType.getLogicalTypeID() == LogicalTypeID::ANY &&
        elemType.getLogicalTypeID() == LogicalTypeID::ANY) {
        elemType = LogicalType::STRING();
        listType = LogicalType::LIST(elemType.copy());
    } else if (listType.getLogicalTypeID() == LogicalTypeID::ANY) {
        listType = LogicalType::LIST(elemType.copy());
    } else if (elemType.getLogicalTypeID() == LogicalTypeID::ANY) {
        if (listType.getPhysicalType() == PhysicalTypeID::LIST ||
            listType.getPhysicalType() == PhysicalTypeID::ARRAY) {
            elemType = ListType::getChildType(listType).copy();
        }
        if (elemType.getLogicalTypeID() == LogicalTypeID::ANY) {
            elemType = LogicalType::STRING();
        }
    }
    TypeUtils::visit(elemType.getPhysicalType(), [&scalarFunction]<typename T>(T) {
        scalarFunction->execFunc =
            ScalarFunction::BinaryExecListStructFunction<list_entry_t, T, int64_t, ListPosition>;
    });
    std::vector<LogicalType> paramTypes;
    paramTypes.push_back(std::move(listType));
    paramTypes.push_back(std::move(elemType));
    return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::INT64());
}

function_set ListPositionFunction::getFunctionSet() {
    function_set result;
    auto func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::ANY}, LogicalTypeID::INT64);
    func->bindFunc = bindFunc;
    result.push_back(std::move(func));
    return result;
}

} // namespace function
} // namespace lbug
