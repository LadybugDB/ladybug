#include "processor/operator/profile.h"

#include "main/plan_printer.h"
#include "processor/execution_context.h"
#include "processor/result/factorized_table_util.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace lbug::common;

namespace lbug {
namespace processor {

void Profile::executeInternal(ExecutionContext* context) {
    const auto planInString =
        main::OpProfileTree(this, *context->profiler).printPlanToOstream().str();
    appendMessage(planInString, storage::MemoryManager::Get(*context->clientContext));
}

void Profile::prepareForReuse(storage::MemoryManager* memoryManager) {
    messageTable = FactorizedTableUtils::getSingleStringColumnFTable(memoryManager);
    PhysicalOperator::prepareForReuse(memoryManager);
}

} // namespace processor
} // namespace lbug
