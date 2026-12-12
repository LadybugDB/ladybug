#include "binder/expression/expression.h"
#include "common/exception/binder.h"
#include "common/exception/runtime.h"
#include "common/json_utils.h"
#include "function/scalar_function.h"
#include "function/utility/vector_utility_functions.h"
#include <format>

using namespace lbug::common;
using namespace lbug::json_extension;

namespace lbug {
namespace function {

static bool isJsonText(const LogicalType& type) {
    return type.getLogicalTypeID() == LogicalTypeID::JSON ||
           type.getLogicalTypeID() == LogicalTypeID::STRING;
}

// yyjson merges and copies a document recursively, one stack frame per level of nesting.
static constexpr uint64_t MAX_DEPTH = 1000;

static void checkDepth(std::string_view text) {
    uint64_t depth = 0;
    auto inString = false;
    for (auto i = 0u; i < text.size(); ++i) {
        auto c = text[i];
        if (inString) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                inString = false;
            }
        } else if (c == '"') {
            inString = true;
        } else if (c == '{' || c == '[') {
            if (++depth > MAX_DEPTH) {
                throw RuntimeException(std::format(
                    "Cannot merge into a JSON property: JSON nested deeper than {} levels.",
                    MAX_DEPTH));
            }
        } else if ((c == '}' || c == ']') && depth > 0) {
            --depth;
        }
    }
}

static JsonWrapper parseJson(std::string text) {
    checkDepth(text);
    // Numbers stay as they are written: the merge must not round the ones it does not replace.
    yyjson_read_err err;
    auto doc = yyjson_read_opts(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW, nullptr, &err);
    if (doc == nullptr) {
        throw RuntimeException(std::format(
            "Cannot merge into a JSON property: invalid JSON, {} at byte {}.", err.msg, err.pos));
    }
    return JsonWrapper(doc);
}

static JsonWrapper readPatch(const ValueVector& patch, sel_t pos) {
    auto json = isJsonText(patch.dataType) ?
                    parseJson(patch.getValue<string_t>(pos).getAsString()) :
                    jsonify(patch, pos);
    if (!yyjson_is_obj(yyjson_doc_get_root(json.ptr))) {
        throw RuntimeException(
            "Cannot merge into a JSON property: the value to merge is not a JSON object.");
    }
    return json;
}

static std::string mergePatch(const JsonWrapper& target, const JsonWrapper& patch) {
    auto merged = jsonToString(mergeJson(target, patch));
    if (merged.empty()) {
        throw RuntimeException(
            "Cannot merge NaN or Infinity into a JSON property: they have no JSON form.");
    }
    return merged;
}

static void execFunc(const std::vector<std::shared_ptr<ValueVector>>& parameters,
    const std::vector<SelectionVector*>& parameterSelVectors, ValueVector& result,
    SelectionVector* resultSelVector, void* /*dataPtr*/) {
    result.resetAuxiliaryBuffer();
    const auto& target = *parameters[0];
    const auto& patch = *parameters[1];
    for (auto i = 0u; i < resultSelVector->getSelSize(); ++i) {
        auto resultPos = (*resultSelVector)[i];
        auto targetPos = (*parameterSelVectors[0])[target.state->isFlat() ? 0 : i];
        auto patchPos = (*parameterSelVectors[1])[patch.state->isFlat() ? 0 : i];
        auto targetIsNull = target.isNull(targetPos);
        if (patch.isNull(patchPos)) {
            result.setNull(resultPos, targetIsNull);
            if (!targetIsNull) {
                auto value = target.getValue<string_t>(targetPos);
                StringVector::addString(&result, resultPos, value);
            }
            continue;
        }
        auto targetJson =
            parseJson(targetIsNull ? "{}" : target.getValue<string_t>(targetPos).getAsString());
        result.setNull(resultPos, false);
        StringVector::addString(&result, resultPos,
            mergePatch(targetJson, readPatch(patch, patchPos)));
    }
}

static std::unique_ptr<FunctionBindData> bindFunc(ScalarBindFuncInput input) {
    const auto& target = *input.arguments[0];
    const auto& patch = *input.arguments[1];
    if (target.getDataType().getLogicalTypeID() != LogicalTypeID::JSON) {
        throw BinderException(
            std::format("Cannot merge into {} with data type {}. Expect a JSON property.",
                target.toString(), target.getDataType().toString()));
    }
    // An untyped NULL or empty list, e.g. a None in a Python dict, has no type to convert from.
    auto patchType = LogicalTypeUtils::purgeAny(patch.getDataType(), LogicalType::STRING());
    switch (patchType.getLogicalTypeID()) {
    case LogicalTypeID::STRUCT:
    case LogicalTypeID::MAP:
    case LogicalTypeID::JSON:
    case LogicalTypeID::STRING:
        break;
    default:
        throw BinderException(std::format("Cannot merge expression {} with data type {} into {}. "
                                          "Expect STRUCT, MAP, JSON or STRING.",
            patch.toString(), patchType.toString(), target.toString()));
    }
    std::vector<LogicalType> paramTypes;
    paramTypes.push_back(LogicalType::JSON());
    paramTypes.push_back(std::move(patchType));
    return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::JSON());
}

function_set JsonMergeIntoFunction::getFunctionSet() {
    function_set result;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::ANY, LogicalTypeID::ANY}, LogicalTypeID::JSON,
        execFunc);
    function->bindFunc = bindFunc;
    result.push_back(std::move(function));
    return result;
}

} // namespace function
} // namespace lbug
