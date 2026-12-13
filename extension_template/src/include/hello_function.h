#pragma once

#include "function/function.h"

namespace lbug {
namespace hello_extension {

// Example scalar function: hello(name) -> 'Hello, <name>!'
// Rename the function (name below) and HelloFunction::getFunctionSet()
// when you bootstrap this template into your own extension.
struct HelloFunction {
    static constexpr const char* name = "HELLO";

    static function::function_set getFunctionSet();
};

} // namespace hello_extension
} // namespace lbug
