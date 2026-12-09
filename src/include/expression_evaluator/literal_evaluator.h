#pragma once

#include "common/types/value/value.h"
#include "expression_evaluator.h"

namespace lbug {
namespace evaluator {

class LiteralExpressionEvaluator : public ExpressionEvaluator {
    static constexpr EvaluatorType type_ = EvaluatorType::LITERAL;

public:
    LiteralExpressionEvaluator(std::shared_ptr<binder::Expression> expression, common::Value value)
        : LiteralExpressionEvaluator{std::move(expression),
              std::make_shared<const common::Value>(std::move(value))} {}
    LiteralExpressionEvaluator(std::shared_ptr<binder::Expression> expression,
        std::shared_ptr<const common::Value> value)
        : ExpressionEvaluator{type_, std::move(expression), true /* isResultFlat */},
          value{std::move(value)} {}

    void evaluate() override;

    void evaluate(common::sel_t count) override;

    bool selectInternal(common::SelectionVector& selVector) override;

    // Copies share the value and never modify it: every worker thread copies the pipeline on every
    // execution, and a list value can be long. A parameter's current value is read from its
    // expression in resolveResultVector.
    std::unique_ptr<ExpressionEvaluator> copy() override {
        return std::make_unique<LiteralExpressionEvaluator>(expression, value);
    }

protected:
    void resolveResultVector(const processor::ResultSet& resultSet,
        storage::MemoryManager* memoryManager) override;

private:
    std::shared_ptr<const common::Value> value;
    std::shared_ptr<common::DataChunkState> flatState;
    std::shared_ptr<common::DataChunkState> unFlatState;
};

} // namespace evaluator
} // namespace lbug
