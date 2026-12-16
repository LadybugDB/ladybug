#include "processor/operator/persistent/set.h"

#include "binder/expression/expression_util.h"

namespace lbug {
namespace processor {

void SetNodeProperty::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    dirtyColumns->resetForQuery(context->queryID);
    for (auto& executor : executors) {
        executor->init(resultSet, context);
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.init(*resultSet);
    }
    for (auto& pathRefreshInfo : pathRefreshInfos) {
        pathRefreshInfo.init(*resultSet);
    }
}

bool SetNodeProperty::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    for (auto& executor : executors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(context, *dirtyColumns);
        }
        executor->set(context, dirtyColumns.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(context, *dirtyColumns);
    }
    for (auto& pathRefreshInfo : pathRefreshInfos) {
        pathRefreshInfo.refresh(context, *dirtyColumns);
    }
    return true;
}

void SetRelProperty::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    dirtyColumns->resetForQuery(context->queryID);
    for (auto& executor : executors) {
        executor->init(resultSet, context);
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.init(*resultSet);
    }
    for (auto& pathRefreshInfo : pathRefreshInfos) {
        pathRefreshInfo.init(*resultSet);
    }
}

bool SetRelProperty::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    for (auto& executor : executors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(context, *dirtyColumns);
        }
        executor->set(context, dirtyColumns.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(context, *dirtyColumns);
    }
    for (auto& pathRefreshInfo : pathRefreshInfos) {
        pathRefreshInfo.refresh(context, *dirtyColumns);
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
