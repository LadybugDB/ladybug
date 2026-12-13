#include "hello_function.h"

#include "function/scalar_function.h"

namespace lbug {
namespace hello_extension {

namespace {

struct HelloOperator {
    static void operation(common::string_t& input, common::string_t& result,
        common::ValueVector& resultVector) {
        std::string greeting = "Hello, ";
        greeting.append(reinterpret_cast<const char*>(input.getData()), input.len);
        greeting += "!";
        common::StringVector::addString(&resultVector, result, greeting);
    }
};

} // namespace

function::function_set HelloFunction::getFunctionSet() {
    function::function_set functionSet;
    functionSet.emplace_back(std::make_unique<function::ScalarFunction>(name,
        std::vector<common::LogicalTypeID>{common::LogicalTypeID::STRING},
        common::LogicalTypeID::STRING,
        function::ScalarFunction::UnaryStringExecFunction<common::string_t, common::string_t,
            HelloOperator>));
    return functionSet;
}

} // namespace hello_extension
} // namespace lbug
