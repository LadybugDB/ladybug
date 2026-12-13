#include "main/prepared_statement.h"

#include "binder/expression/expression.h"           // IWYU pragma: keep
#include "binder/expression/parameter_expression.h" // IWYU pragma: keep
#include "common/arrow/arrow_converter.h"
#include "common/exception/binder.h"
#include "common/types/types.h"
#include "common/types/value/value.h"
#include "main/prepared_statement_manager.h"
#include "planner/operator/logical_plan.h" // IWYU pragma: keep
#include "processor/physical_plan.h"       // IWYU pragma: keep
#include <format>

using namespace lbug::common;

namespace lbug {
namespace main {

CachedPreparedStatement::CachedPreparedStatement() = default;
CachedPreparedStatement::~CachedPreparedStatement() = default;

std::vector<std::string> CachedPreparedStatement::getColumnNames() const {
    if (!columnNames.empty()) {
        return columnNames;
    }
    std::vector<std::string> names;
    for (auto& column : columns) {
        names.push_back(column->toString());
    }
    return names;
}

std::vector<LogicalType> CachedPreparedStatement::getColumnTypes() const {
    std::vector<LogicalType> types;
    for (auto& column : columns) {
        types.push_back(column->getDataType().copy());
    }
    return types;
}

bool PreparedStatement::isSuccess() const {
    return success;
}

std::string PreparedStatement::getErrorMessage() const {
    return errMsg;
}

bool PreparedStatement::isReadOnly() const {
    return readOnly;
}

StatementType PreparedStatement::getStatementType() const {
    return preparedSummary.statementType;
}

std::vector<std::string> PreparedStatement::getColumnNames() const {
    if (auto manager = ownerManager.lock()) {
        if (auto* cached = manager->getCachedStatement(cachedPreparedStatementName)) {
            return cached->getColumnNames();
        }
    }
    return {};
}

std::vector<LogicalType> PreparedStatement::getColumnTypes() const {
    if (auto manager = ownerManager.lock()) {
        if (auto* cached = manager->getCachedStatement(cachedPreparedStatementName)) {
            return cached->getColumnTypes();
        }
    }
    return {};
}

std::unique_ptr<ArrowSchema> PreparedStatement::getArrowSchema() const {
    return ArrowConverter::toArrowSchema(getColumnTypes(), getColumnNames(),
        false /* fallbackExtensionTypes */);
}

// LogicalType equality ignores STRUCT field names, but a plan reads struct fields by the position
// their names had when it was bound. UNION, NODE and REL are structs physically, and MAP is a list
// of structs.
static bool hasSameTypeAndFieldNames(const LogicalType& left, const LogicalType& right) {
    if (left != right) {
        return false;
    }
    switch (left.getPhysicalType()) {
    case PhysicalTypeID::STRUCT: {
        const auto& leftFields = StructType::getFields(left);
        const auto& rightFields = StructType::getFields(right);
        for (auto i = 0u; i < leftFields.size(); i++) {
            if (leftFields[i].getName() != rightFields[i].getName() ||
                !hasSameTypeAndFieldNames(leftFields[i].getType(), rightFields[i].getType())) {
                return false;
            }
        }
        return true;
    }
    case PhysicalTypeID::LIST:
        return hasSameTypeAndFieldNames(ListType::getChildType(left),
            ListType::getChildType(right));
    case PhysicalTypeID::ARRAY:
        return hasSameTypeAndFieldNames(ArrayType::getChildType(left),
            ArrayType::getChildType(right));
    case PhysicalTypeID::ANY:
    case PhysicalTypeID::BOOL:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::INT128:
    case PhysicalTypeID::DOUBLE:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::INTERVAL:
    case PhysicalTypeID::INTERNAL_ID:
    case PhysicalTypeID::ALP_EXCEPTION_FLOAT:
    case PhysicalTypeID::ALP_EXCEPTION_DOUBLE:
    case PhysicalTypeID::UINT128:
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::JSON:
    case PhysicalTypeID::POINTER:
        return true;
    }
    return false;
}

bool PreparedStatement::canReuseCachedPlanWith(
    const std::unordered_map<std::string, std::unique_ptr<Value>>& inputParams) const {
    if (!unknownParameters.empty() && !unknownParametersBound) {
        return false;
    }
    for (auto& [key, value] : inputParams) {
        if (!parameterMap.contains(key)) {
            return false;
        }
        if (!hasSameTypeAndFieldNames(parameterMap.at(key)->getDataType(), value->getDataType())) {
            return false;
        }
    }
    return true;
}

static void validateParam(const std::string& paramName, Value* newVal, Value* oldVal) {
    if (newVal->getDataType().getLogicalTypeID() == LogicalTypeID::POINTER &&
        newVal->getValue<uint8_t*>() != oldVal->getValue<uint8_t*>()) {
        throw BinderException(std::format(
            "When preparing the current statement the dataframe passed into parameter "
            "'{}' was different from the one provided during prepare. Dataframes parameters "
            "are only used during prepare; please make sure that they are either not passed into "
            "execute or they match the one passed during prepare.",
            paramName));
    }
}

std::unordered_set<std::string> PreparedStatement::getKnownParameters() {
    std::unordered_set<std::string> result;
    for (auto& [k, _] : parameterMap) {
        result.insert(k);
    }
    return result;
}

void PreparedStatement::updateParameter(const std::string& name, Value* value) {
    DASSERT(parameterMap.contains(name));
    validateParam(name, value, parameterMap.at(name).get());
    *parameterMap.at(name) = std::move(*value);
}

void PreparedStatement::addParameter(const std::string& name, Value* value) {
    parameterMap.insert({name, std::make_shared<Value>(*value)});
}

void PreparedStatement::setParameter(const std::string& name, Value value) {
    if (!parameterMap.contains(name)) {
        throw BinderException(std::format("Parameter {} not found.", name));
    }
    auto& oldValue = parameterMap.at(name);
    if (!hasSameTypeAndFieldNames(oldValue->getDataType(), value.getDataType())) {
        throw BinderException(std::format("Cannot update parameter {} with type {}. Expected {}.",
            name, value.getDataType().toString(), oldValue->getDataType().toString()));
    }
    validateParam(name, &value, oldValue.get());
    *oldValue = std::move(value);
}

PreparedStatement::~PreparedStatement() {
    // Unregister from the CachedPreparedStatementManager so the cached parsed statement,
    // logical plan, and physical plan are freed with the statement instead of living until
    // the connection is closed (see https://github.com/LadybugDB/ladybug/issues/849).
    // Statements that failed to prepare were never registered (empty name), and if the
    // owning ClientContext is already gone the weak_ptr is expired - both no-ops.
    if (!cachedPreparedStatementName.empty()) {
        if (auto manager = ownerManager.lock()) {
            manager->removeStatement(cachedPreparedStatementName);
        }
    }
}

std::unique_ptr<PreparedStatement> PreparedStatement::getPreparedStatementWithError(
    const std::string& errorMessage) {
    auto preparedStatement = std::make_unique<PreparedStatement>();
    preparedStatement->success = false;
    preparedStatement->errMsg = errorMessage;
    return preparedStatement;
}

} // namespace main
} // namespace lbug
