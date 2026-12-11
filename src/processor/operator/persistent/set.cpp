#include "processor/operator/persistent/set.h"

#include "binder/expression/expression_util.h"

namespace lbug {
namespace processor {

void SetNodeProperty::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    pendingValues->resetForQuery(context->queryID);
    for (auto& executor : executors) {
        executor->init(resultSet, context);
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.init(*resultSet);
    }
}

bool SetNodeProperty::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    for (auto& executor : executors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(*pendingValues);
    }
    return true;
}

void SetRelProperty::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    pendingValues->resetForQuery(context->queryID);
    for (auto& executor : executors) {
        executor->init(resultSet, context);
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.init(*resultSet);
    }
}

bool SetRelProperty::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    for (auto& executor : executors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(*pendingValues);
    }
    return true;
}

std::string SetPropertyPrintInfo::toString() const {
    std::string result = "Properties: ";
    result += binder::ExpressionUtil::toString(expressions);
    return result;
}
} // namespace processor
} // namespace lbug
