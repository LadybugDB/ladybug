#include "expression_evaluator/function_evaluator.h"

#include "binder/expression/scalar_function_expression.h"
#include "expression_evaluator/branch_selection.h"
#include "function/sequence/sequence_functions.h"

using namespace lbug::common;
using namespace lbug::processor;
using namespace lbug::storage;
using namespace lbug::main;
using namespace lbug::binder;
using namespace lbug::function;

namespace lbug {
namespace evaluator {

namespace {

bool copyAllPositions(const SelectionVector& srcSel, SelectionVector& dstSel) {
    const auto selSize = srcSel.getSelSize();
    auto outBuf = dstSel.getMutableBuffer();
    if (srcSel.isUnfiltered()) {
        for (auto i = 0u; i < selSize; ++i) {
            outBuf[i] = i;
        }
    } else {
        for (auto i = 0u; i < selSize; ++i) {
            outBuf[i] = srcSel[i];
        }
    }
    dstSel.setSelSize(selSize);
    return selSize > 0;
}

} // namespace

FunctionExpressionEvaluator::FunctionExpressionEvaluator(std::shared_ptr<Expression> expression,
    std::vector<std::unique_ptr<ExpressionEvaluator>> children)
    : ExpressionEvaluator{type_, std::move(expression), std::move(children)} {
    auto& functionExpr = this->expression->constCast<ScalarFunctionExpression>();
    function = functionExpr.getFunction().copy();
    bindData = functionExpr.getBindData()->copy();
    if (isShortCircuitBoolean()) {
        rhsMask = std::make_unique<SelectionVector>(DEFAULT_VECTOR_CAPACITY);
    }
}

bool FunctionExpressionEvaluator::isShortCircuitBoolean() const {
    return (expression->expressionType == ExpressionType::AND ||
               expression->expressionType == ExpressionType::OR) &&
           children.size() == 2;
}

void FunctionExpressionEvaluator::evaluateShortCircuitBoolean(ClientContext* ctx) {
    const bool isAnd = expression->expressionType == ExpressionType::AND;
    const bool shortCircuitValue = !isAnd;
    auto* leftEval = children[0].get();
    auto* rightEval = children[1].get();
    leftEval->evaluate();
    auto* leftVec = leftEval->resultVector.get();
    const bool leftFlat = leftVec->state->isFlat();
    const bool rightFlat = rightEval->resultVector->state->isFlat();

    if (leftFlat) {
        const auto lPos = leftVec->state->getSelVector()[0];
        if (!leftVec->isNull(lPos) && leftVec->getValue<bool>(lPos) == shortCircuitValue) {
            const auto& resSel = resultVector->state->getSelVector();
            for (auto i = 0u; i < resSel.getSelSize(); ++i) {
                const auto pos = resSel[i];
                resultVector->setValue<bool>(pos, shortCircuitValue);
                resultVector->setNull(pos, false);
            }
            return;
        }
        rightEval->evaluate();
        if (function->execFunc != nullptr) {
            bindData->clientContext = ctx;
            runExecFunc(bindData.get());
        }
        return;
    }

    const auto& leftSel = leftVec->state->getSelVector();
    const auto fullSelSize = leftSel.getSelSize();
    if (rightFlat) {
        bool anyNeedsRight = false;
        for (auto i = 0u; i < fullSelSize; ++i) {
            const auto pos = leftSel[i];
            if (leftVec->isNull(pos) || leftVec->getValue<bool>(pos) != shortCircuitValue) {
                anyNeedsRight = true;
                break;
            }
        }
        if (!anyNeedsRight) {
            for (auto i = 0u; i < fullSelSize; ++i) {
                const auto pos = leftSel[i];
                resultVector->setValue<bool>(pos, shortCircuitValue);
                resultVector->setNull(pos, false);
            }
            return;
        }
        rightEval->evaluate();
        if (function->execFunc != nullptr) {
            bindData->clientContext = ctx;
            runExecFunc(bindData.get());
        }
        return;
    }

    rhsMask->setToFiltered();
    auto rhsBuf = rhsMask->getMutableBuffer();
    sel_t rhsCount = 0;
    for (auto i = 0u; i < fullSelSize; ++i) {
        const auto pos = leftSel[i];
        if (!leftVec->isNull(pos) && leftVec->getValue<bool>(pos) == shortCircuitValue) {
            resultVector->setValue<bool>(pos, shortCircuitValue);
            resultVector->setNull(pos, false);
        } else {
            rhsBuf[rhsCount++] = pos;
        }
    }
    rhsMask->setSelSize(rhsCount);
    if (rhsCount == 0) {
        return;
    }
    if (rhsCount == fullSelSize) {
        rightEval->evaluate();
        if (function->execFunc != nullptr) {
            bindData->clientContext = ctx;
            runExecFunc(bindData.get());
        }
        return;
    }
    branchStatesScratch.clear();
    collectBranchStates(rightEval, branchStatesScratch);
    ScopedBranchSelection narrowRight(branchStatesScratch, *rhsMask);
    rightEval->evaluate();
    if (function->execFunc != nullptr) {
        bindData->clientContext = ctx;
        runExecFunc(bindData.get());
    }
}

bool FunctionExpressionEvaluator::selectShortCircuitBoolean(SelectionVector& selVector) {
    const bool isAnd = expression->expressionType == ExpressionType::AND;
    const bool shortCircuitValue = !isAnd;
    auto* leftEval = children[0].get();
    auto* rightEval = children[1].get();
    leftEval->evaluate();
    auto* leftVec = leftEval->resultVector.get();
    const bool leftFlat = leftVec->state->isFlat();
    const bool rightFlat = rightEval->resultVector->state->isFlat();

    if (leftFlat) {
        const auto lPos = leftVec->state->getSelVector()[0];
        // Only non-NULL FALSE dominates AND, and only non-NULL TRUE dominates OR.
        // NULL rows still evaluate the right operand so errors propagate consistently with
        // three-valued logic (NULL AND error = error).
        if (!leftVec->isNull(lPos) && leftVec->getValue<bool>(lPos) == shortCircuitValue) {
            if (isAnd) {
                if (!rightFlat) {
                    selVector.setSelSize(0);
                }
                return false;
            }
            if (rightFlat) {
                return true;
            }
            return copyAllPositions(rightEval->resultVector->state->getSelVector(), selVector);
        }
        rightEval->evaluate();
        return function->selectFunc(parameters, selVector, bindData.get());
    }

    const auto& leftSel = leftVec->state->getSelVector();
    const auto fullSelSize = leftSel.getSelSize();
    if (rightFlat) {
        // selVector can share its buffer with leftSel (e.g. after an earlier filter), so it is only
        // written once leftSel is no longer needed.
        sel_t numTrue = 0;
        bool hasNull = false;
        for (auto i = 0u; i < fullSelSize; ++i) {
            const auto pos = leftSel[i];
            const bool isNull = leftVec->isNull(pos);
            hasNull |= isNull;
            numTrue += (!isNull && leftVec->getValue<bool>(pos));
        }
        auto selectLeftTrue = [&]() {
            auto outBuf = selVector.getMutableBuffer();
            sel_t numSelected = 0;
            for (auto i = 0u; i < fullSelSize; ++i) {
                const auto pos = leftSel[i];
                outBuf[numSelected] = pos;
                numSelected += (!leftVec->isNull(pos) && leftVec->getValue<bool>(pos));
            }
            selVector.setSelSize(numSelected);
            return numSelected > 0;
        };
        if (isAnd) {
            if (numTrue == 0 && !hasNull) {
                selVector.setSelSize(0);
                return false;
            }
            rightEval->evaluate();
            if (numTrue == 0) {
                selVector.setSelSize(0);
                return false;
            }
            auto* rightVec = rightEval->resultVector.get();
            const auto rPos = rightVec->state->getSelVector()[0];
            if (rightVec->isNull(rPos) || !rightVec->getValue<bool>(rPos)) {
                selVector.setSelSize(0);
                return false;
            }
            return selectLeftTrue();
        }
        if (numTrue == fullSelSize) {
            return copyAllPositions(leftSel, selVector);
        }
        rightEval->evaluate();
        auto* rightVec = rightEval->resultVector.get();
        const auto rPos = rightVec->state->getSelVector()[0];
        if (!rightVec->isNull(rPos) && rightVec->getValue<bool>(rPos)) {
            return copyAllPositions(leftSel, selVector);
        }
        return selectLeftTrue();
    }

    rhsMask->setToFiltered();
    auto rhsBuf = rhsMask->getMutableBuffer();
    sel_t rhsCount = 0;
    for (auto i = 0u; i < fullSelSize; ++i) {
        const auto pos = leftSel[i];
        if (leftVec->isNull(pos) || leftVec->getValue<bool>(pos) != shortCircuitValue) {
            rhsBuf[rhsCount++] = pos;
        }
    }
    rhsMask->setSelSize(rhsCount);
    if (rhsCount == 0) {
        if (isAnd) {
            selVector.setSelSize(0);
            return false;
        }
        return copyAllPositions(leftSel, selVector);
    }
    if (rhsCount == fullSelSize) {
        rightEval->evaluate();
        return function->selectFunc(parameters, selVector, bindData.get());
    }
    {
        branchStatesScratch.clear();
        collectBranchStates(rightEval, branchStatesScratch);
        ScopedBranchSelection narrowRight(branchStatesScratch, *rhsMask);
        rightEval->evaluate();
    }
    auto* rightVec = rightEval->resultVector.get();
    auto outBuf = selVector.getMutableBuffer();
    sel_t numSelected = 0;
    if (isAnd) {
        for (auto i = 0u; i < rhsCount; ++i) {
            const auto pos = (*rhsMask)[i];
            outBuf[numSelected] = pos;
            numSelected +=
                (!leftVec->isNull(pos) && !rightVec->isNull(pos) && rightVec->getValue<bool>(pos));
        }
    } else {
        for (auto i = 0u; i < fullSelSize; ++i) {
            const auto pos = leftSel[i];
            const bool leftTrue = !leftVec->isNull(pos) && leftVec->getValue<bool>(pos);
            const bool selected =
                leftTrue || (!rightVec->isNull(pos) && rightVec->getValue<bool>(pos));
            outBuf[numSelected] = pos;
            numSelected += selected;
        }
    }
    selVector.setSelSize(numSelected);
    return numSelected > 0;
}

void FunctionExpressionEvaluator::evaluate() {
    auto ctx = localState.clientContext;
    if (isShortCircuitBoolean()) {
        evaluateShortCircuitBoolean(ctx);
        return;
    }
    for (auto& child : children) {
        child->evaluate();
    }
    if (function->execFunc != nullptr) {
        bindData->clientContext = ctx;
        runExecFunc(bindData.get());
    }
}

void FunctionExpressionEvaluator::evaluate(common::sel_t count) {
    DASSERT(expression->constCast<ScalarFunctionExpression>().getFunction().name ==
            NextValFunction::name);
    for (auto& child : children) {
        child->evaluate(count);
    }
    bindData->count = count;
    bindData->clientContext = localState.clientContext;
    runExecFunc(bindData.get());
}

bool FunctionExpressionEvaluator::selectInternal(SelectionVector& selVector) {
    if (isShortCircuitBoolean()) {
        return selectShortCircuitBoolean(selVector);
    }
    for (auto& child : children) {
        child->evaluate();
    }
    // Temporary code path for function whose return type is BOOL but select interface is not
    // implemented (e.g. list_contains over DOUBLE elements). We should remove this if statement
    // eventually.
    if (function->selectFunc == nullptr) {
        DASSERT(resultVector->dataType.getLogicalTypeID() == LogicalTypeID::BOOL);
        runExecFunc();
        return updateSelectedPos(selVector);
    }
    return function->selectFunc(parameters, selVector, bindData.get());
}

void FunctionExpressionEvaluator::runExecFunc(void* dataPtr) {
    function->execFunc(parameters, common::SelectionVector::fromValueVectors(parameters),
        *resultVector, resultVector->getSelVectorPtr(), dataPtr);
}

void FunctionExpressionEvaluator::resolveResultVector(const ResultSet& /*resultSet*/,
    MemoryManager* memoryManager) {
    resultVector = std::make_shared<ValueVector>(expression->dataType.copy(), memoryManager);
    std::vector<ExpressionEvaluator*> inputEvaluators;
    inputEvaluators.reserve(children.size());
    for (auto& child : children) {
        parameters.push_back(child->resultVector);
        inputEvaluators.push_back(child.get());
    }
    resolveResultStateFromChildren(inputEvaluators);
    if (function->compileFunc != nullptr) {
        function->compileFunc(bindData.get(), parameters, resultVector);
    }
}

} // namespace evaluator
} // namespace lbug
