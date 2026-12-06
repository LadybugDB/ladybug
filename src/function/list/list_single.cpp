#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"

using namespace lbug::common;

namespace lbug {
namespace function {

std::optional<bool> singleHandler(uint64_t numTrue, uint64_t numNull, uint64_t /*originalSize*/) {
    if (numTrue > 1) {
        return false;
    }
    // With a NULL, the answer depends on what it stands for: a single true needs exactly one true
    // element, and a NULL could make it zero or two.
    return numNull > 0 ? std::nullopt : std::optional<bool>(numTrue == 1);
}

function_set ListSingleFunction::getFunctionSet() {
    function_set result;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::ANY}, LogicalTypeID::BOOL,
        std::bind(execQuantifierFunc, singleHandler, std::placeholders::_1, std::placeholders::_2,
            std::placeholders::_3, std::placeholders::_4, std::placeholders::_5));
    function->bindFunc = bindQuantifierFunc;
    function->isListLambda = true;
    result.push_back(std::move(function));
    return result;
}

} // namespace function
} // namespace lbug
