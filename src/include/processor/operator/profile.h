#pragma once

#include "processor/operator/sink.h"

namespace lbug {
namespace processor {

// The root of a profiled plan. It prints the plan's operators with what they measured.
class Profile final : public SimpleSink {
    static constexpr PhysicalOperatorType type_ = PhysicalOperatorType::PROFILE;

public:
    Profile(std::shared_ptr<FactorizedTable> messageTable, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : SimpleSink{type_, std::move(messageTable), id, std::move(printInfo)} {}

    void executeInternal(ExecutionContext* context) override;

    // Each execution writes its plan into a table of its own: the result of an earlier one may
    // still read the previous table.
    void prepareForReuse(storage::MemoryManager* memoryManager) override;

    std::unique_ptr<PhysicalOperator> copy() override {
        auto result = std::make_unique<Profile>(messageTable, id, printInfo->copy());
        for (auto& child : children) {
            result->addChild(child->copy());
        }
        return result;
    }
};

} // namespace processor
} // namespace lbug
