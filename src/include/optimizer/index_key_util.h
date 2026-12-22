#pragma once

#include "binder/expression/expression.h"

namespace lbug {
namespace optimizer {

// The binder compares an integer property with a wider constant as CAST(property) = constant, as
// for an INT32 key and an INT64 literal. These let the index rewrites look through that cast.
struct IndexKeyUtil {
    // `expression` without its built-in casts that keep every value of an integer type.
    static std::shared_ptr<binder::Expression> stripWideningCasts(
        const std::shared_ptr<binder::Expression>& expression);
    // The constant `key` as a value of the integer type `keyType`, or `key` itself if it has that
    // type. A value outside keyType's range equals no key, so it becomes NULL, which index lookups
    // skip. Returns nullptr for other types.
    static std::shared_ptr<binder::Expression> castToKeyType(
        const std::shared_ptr<binder::Expression>& key, const common::LogicalType& keyType);
    // As castToKeyType, for each element of the constant list `list`.
    static std::shared_ptr<binder::Expression> castToKeyListType(
        const std::shared_ptr<binder::Expression>& list, const common::LogicalType& keyType);
    // A literal or a parameter, possibly under casts.
    static bool isConstant(const std::shared_ptr<binder::Expression>& expression);
};

} // namespace optimizer
} // namespace lbug
