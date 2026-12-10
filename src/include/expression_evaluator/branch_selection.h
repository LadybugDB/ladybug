#pragma once

#include <algorithm>
#include <cstring>
#include <vector>

#include "expression_evaluator/case_evaluator.h"

namespace lbug {
namespace evaluator {

// Collect the distinct row-indexed data chunk states that feed a branch evaluator, so the
// branch can be evaluated on a narrowed selection of rows. Recurses into `children` and,
// for nested CASE evaluators, into their WHEN/THEN/ELSE evaluators (kept outside `children`).
// Element-indexed evaluators (e.g. list-lambda roots, which run over list elements rather
// than batch rows) are deliberately not descended into: narrowing their vectors with row
// positions would corrupt them.
inline void collectBranchStates(ExpressionEvaluator* evaluator,
    std::vector<common::DataChunkState*>& states) {
    if (evaluator == nullptr || evaluator->resultVector == nullptr ||
        evaluator->resultVector->state == nullptr) {
        return;
    }
    auto* state = evaluator->resultVector->state.get();
    if (std::find(states.begin(), states.end(), state) == states.end()) {
        states.push_back(state);
    }
    if (evaluator->getEvaluatorType() == EvaluatorType::CASE_ELSE) {
        auto& caseEvaluator = evaluator->cast<CaseExpressionEvaluator>();
        for (auto& alternative : caseEvaluator.getAlternativeEvaluators()) {
            collectBranchStates(alternative.whenEvaluator.get(), states);
            collectBranchStates(alternative.thenEvaluator.get(), states);
        }
        collectBranchStates(caseEvaluator.getElseEvaluator(), states);
    } else {
        for (auto& child : evaluator->getChildren()) {
            collectBranchStates(child.get(), states);
        }
    }
}

// Narrows every given row-indexed state to `mask` for the lifetime of the guard and restores
// the original selections on destruction (including when the guarded evaluation throws).
class ScopedBranchSelection {
public:
    ScopedBranchSelection(const std::vector<common::DataChunkState*>& states,
        const common::SelectionVector& mask) {
        const auto maskSize = mask.getSelSize();
        if (maskSize == 0) {
            return;
        }
        const auto maskPositions = mask.getSelectedPositions();
        for (auto* state : states) {
            if (state == nullptr || state->isFlat()) {
                continue;
            }
            auto& selVector = state->getSelVectorUnsafe();
            SavedSelection saved;
            saved.state = state;
            saved.selSize = selVector.getSelSize();
            saved.unfiltered = selVector.isUnfiltered();
            saved.positions.assign(selVector.getSelectedPositions().begin(),
                selVector.getSelectedPositions().end());
            selVector.setToFiltered();
            std::memcpy(selVector.getMutableBuffer().data(), maskPositions.data(),
                maskSize * sizeof(common::sel_t));
            selVector.setSelSize(maskSize);
            savedSelections.push_back(std::move(saved));
        }
    }

    ~ScopedBranchSelection() {
        for (auto& saved : savedSelections) {
            auto& selVector = saved.state->getSelVectorUnsafe();
            if (saved.unfiltered) {
                selVector.setToUnfiltered(saved.selSize);
            } else {
                selVector.setToFiltered();
                std::memcpy(selVector.getMutableBuffer().data(), saved.positions.data(),
                    saved.selSize * sizeof(common::sel_t));
                selVector.setSelSize(saved.selSize);
            }
        }
    }

    DELETE_COPY_AND_MOVE(ScopedBranchSelection);

private:
    struct SavedSelection {
        common::DataChunkState* state = nullptr;
        common::sel_t selSize = 0;
        bool unfiltered = false;
        std::vector<common::sel_t> positions;
    };

    std::vector<SavedSelection> savedSelections;
};

} // namespace evaluator
} // namespace lbug
