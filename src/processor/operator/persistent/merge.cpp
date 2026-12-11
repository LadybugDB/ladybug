#include "processor/operator/persistent/merge.h"

#include "binder/expression/expression_util.h"
#include "main/client_context.h"

namespace lbug {
namespace processor {

std::string MergePrintInfo::toString() const {
    std::string result = "Pattern: ";
    result += binder::ExpressionUtil::toString(pattern);
    if (!onMatch.empty()) {
        result += ", ON MATCH SET: " + binder::ExpressionUtil::toString(onMatch);
    }
    if (!onCreate.empty()) {
        result += ", ON CREATE SET: " + binder::ExpressionUtil::toString(onCreate);
    }
    return result;
}

void Merge::initLocalStateInternal(ResultSet* resultSet_, ExecutionContext* context) {
    pendingValues->resetForQuery(context->queryID);
    for (auto& executor : nodeInsertExecutors) {
        executor.init(resultSet, context);
    }
    for (auto& executor : relInsertExecutors) {
        executor.init(resultSet, context);
    }
    for (auto& executor : onCreateNodeSetExecutors) {
        executor->init(resultSet, context);
    }
    for (auto& executor : onCreateRelSetExecutors) {
        executor->init(resultSet, context);
    }
    for (auto& executor : onMatchNodeSetExecutors) {
        executor->init(resultSet, context);
    }
    for (auto& executor : onMatchRelSetExecutors) {
        executor->init(resultSet, context);
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.init(*resultSet);
    }
    for (auto& evaluator : info.keyEvaluators) {
        evaluator->init(*resultSet_, context->clientContext);
    }
    localState.init(*resultSet, context->clientContext, info);
}

void MergeLocalState::init(ResultSet& resultSet, main::ClientContext* context, MergeInfo& info) {
    std::vector<common::LogicalType> types;
    // Clear for pooled-plan reuse (fresh states start empty).
    keyVectors.clear();
    for (auto& evaluator : info.keyEvaluators) {
        auto keyVector = evaluator->resultVector.get();
        types.push_back(keyVector->dataType.copy());
        keyVectors.push_back(keyVector);
    }
    // TODO: remove types
    hashTable = std::make_unique<PatternCreationInfoTable>(*storage::MemoryManager::Get(*context),
        std::move(types), std::move(info.tableSchema));
    existenceVector = resultSet.getValueVector(info.existenceMark).get();
}

bool MergeLocalState::patternExists() const {
    DASSERT(existenceVector->state->getSelVector().getSelSize() == 1);
    auto pos = existenceVector->state->getSelVector()[0];
    return existenceVector->getValue<bool>(pos);
}

void Merge::executeOnMatch(ExecutionContext* context) {
    for (auto& executor : onMatchNodeSetExecutors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& executor : onMatchRelSetExecutors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(*pendingValues);
    }
}

void Merge::executeOnCreatedPattern(PatternCreationInfo& patternCreationInfo,
    ExecutionContext* context) {
    for (auto i = 0u; i < nodeInsertExecutors.size(); ++i) {
        auto& executor = nodeInsertExecutors[i];
        if (info.storeInsertedPatternIDs) {
            executor.skipInsert(patternCreationInfo.getPatternID(i), context->clientContext);
        } else {
            executor.skipInsert();
        }
    }
    for (auto& executor : relInsertExecutors) {
        executor.skipInsert();
    }
    for (auto i = 0u; i < onMatchNodeSetExecutors.size(); i++) {
        auto& executor = onMatchNodeSetExecutors[i];
        auto nodeIDToSet = patternCreationInfo.getPatternID(i);
        executor->setNodeID(nodeIDToSet);
    }
    for (auto i = 0u; i < onMatchRelSetExecutors.size(); i++) {
        auto& executor = onMatchRelSetExecutors[i];
        auto relIDToSet = patternCreationInfo.getPatternID(i + onMatchNodeSetExecutors.size());
        executor->setRelID(relIDToSet);
    }
    for (auto& executor : onMatchNodeSetExecutors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& executor : onMatchRelSetExecutors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(*pendingValues);
    }
}

void Merge::executeOnNewPattern(PatternCreationInfo& patternCreationInfo,
    ExecutionContext* context) {
    // do insert and on create
    for (auto i = 0u; i < nodeInsertExecutors.size(); i++) {
        auto& executor = nodeInsertExecutors[i];
        executor.setNodeIDVectorToNonNull();
        auto nodeID = executor.insert(context->clientContext);
        patternCreationInfo.updateID(i, info.executorInfo, info.storeInsertedPatternIDs, nodeID);
    }
    for (auto i = 0u; i < relInsertExecutors.size(); i++) {
        auto& executor = relInsertExecutors[i];
        auto relID = executor.insert(context->clientContext);
        patternCreationInfo.updateID(i + nodeInsertExecutors.size(), info.executorInfo,
            info.storeInsertedPatternIDs, relID);
    }
    for (auto& executor : onCreateNodeSetExecutors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& executor : onCreateRelSetExecutors) {
        for (auto& refreshInfo : propertyRefreshInfos) {
            refreshInfo.refresh(*pendingValues);
        }
        executor->set(context, pendingValues.get());
    }
    for (auto& refreshInfo : propertyRefreshInfos) {
        refreshInfo.refresh(*pendingValues);
    }
}

bool Merge::executeNoMatch(ExecutionContext* context) {
    for (auto& evaluator : info.keyEvaluators) {
        evaluator->evaluate();
    }
    auto patternCreationInfo = localState.getPatternCreationInfo();
    if (patternCreationInfo.hasCreated) {
        if (info.suppressDuplicateCreatedOutput) {
            return false;
        }
        executeOnCreatedPattern(patternCreationInfo, context);
    } else {
        executeOnNewPattern(patternCreationInfo, context);
    }
    return true;
}

bool Merge::getNextTuplesInternal(ExecutionContext* context) {
    while (children[0]->getNextTuple(context)) {
        if (localState.patternExists()) {
            executeOnMatch(context);
            return true;
        }
        if (executeNoMatch(context)) {
            return true;
        }
    }
    return false;
}

} // namespace processor
} // namespace lbug
