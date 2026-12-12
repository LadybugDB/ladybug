#include "expression_evaluator/expression_evaluator.h"

#include "common/exception/runtime.h"
#include "main/client_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace evaluator {

void ExpressionEvaluator::init(const processor::ResultSet& resultSet,
    main::ClientContext* clientContext) {
    localState.clientContext = clientContext;
    for (auto& child : children) {
        child->init(resultSet, clientContext);
    }
    resolveResultVector(resultSet, storage::MemoryManager::Get(*clientContext));
}

void ExpressionEvaluator::resolveResultStateFromChildren(
    const std::vector<ExpressionEvaluator*>& inputEvaluators) {
    if (resultVector->state != nullptr) {
        return;
    }
    for (auto& input : inputEvaluators) {
        if (!input->isResultFlat()) {
            isResultFlat_ = false;
            resultVector->setState(input->resultVector->state);
            return;
        }
    }
    // All children are flat.
    isResultFlat_ = true;
    // We need to leave capacity for multiple evaluations
    resultVector->setState(std::make_shared<DataChunkState>());
    resultVector->state->initOriginalAndSelectedSize(1);
    resultVector->state->setToFlat();
}

void ExpressionEvaluator::evaluate(common::sel_t) {
    // LCOV_EXCL_START
    throw RuntimeException(std::format("Cannot evaluate expression {} with count. This should "
                                       "never happen.",
        expression->toString()));
    // LCOV_EXCL_STOP
}

bool ExpressionEvaluator::select(common::SelectionVector& selVector,
    bool shouldSetSelVectorToFiltered) {
    if (resultVector->state->isFlat()) {
        // A flat result leaves selVector unwritten, so a switch to its buffer would expose
        // positions left from an earlier batch. Switch with a copy of the current positions.
        if (shouldSetSelVectorToFiltered && selVector.isUnfiltered()) {
            selVector.makeDynamic();
        }
        RUNTIME_CHECK(const auto sizeBefore = selVector.getSelSize());
        RUNTIME_CHECK(const auto firstPosBefore = sizeBefore > 0 ? selVector[0] : 0);
        const bool selected = selectInternal(selVector);
        DASSERT(!selected || (selVector.getSelSize() == sizeBefore &&
                                 (sizeBefore == 0 || selVector[0] == firstPosBefore)));
        return selected;
    }
    RUNTIME_CHECK(const auto resultSizeBefore = resultVector->state->getSelVector().getSelSize());
    const bool selected = selectInternal(selVector);
    // Some implementations return false without writing selVector, and callers may keep using
    // it after a false return.
    if (!selected) {
        selVector.setSelSize(0);
    }
    if (shouldSetSelVectorToFiltered && selVector.isUnfiltered()) {
        selVector.setToFiltered();
    }
    DASSERT(
        !selected || (selVector.getSelSize() > 0 && selVector.getSelSize() <= resultSizeBefore));
    return selected;
}

} // namespace evaluator
} // namespace lbug
