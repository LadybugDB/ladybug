#include "function/gds/gds.h"
#include "planner/operator/sip/logical_semi_masker.h"
#include "processor/operator/recursive_extend.h"
#include "processor/operator/scan/scan_multi_rel_tables.h"
#include "processor/operator/scan/scan_node_table.h"
#include "processor/operator/scan/scan_rel_table.h"
#include "processor/operator/semi_masker.h"
#include "processor/operator/table_function_call.h"
#include "processor/plan_mapper.h"

using namespace lbug::common;
using namespace lbug::planner;

namespace lbug {
namespace processor {

// masksPerTable is collected from semiMasker.
// maskPerTable is collected from target operator, i.e. GDS, scan, ...
// Normally the two maps should have the same tableIDs.
// An exception is in GDS with filtered projected graph, multiple semiMasker will work on
// the same target GDS operator so masksPerTable may have fewer tableIDs.
static bool initMask(table_id_map_t<std::vector<SemiMask*>>& masksPerTable,
    const table_id_map_t<SemiMask*>& maskPerTable) {
    auto attached = false;
    for (auto& [tableID, masks] : masksPerTable) {
        auto it = maskPerTable.find(tableID);
        if (it == maskPerTable.end()) {
            // The target does not hold a mask for this table (e.g. a GDS target with
            // fewer tables, or a scan whose mask lives elsewhere). Leave it unpruned.
            continue;
        }
        auto mask = it->second;
        mask->enable();
        masks.emplace_back(mask);
        attached = true;
    }
    return attached;
}

std::unique_ptr<PhysicalOperator> PlanMapper::mapSemiMasker(
    const LogicalOperator* logicalOperator) {
    const auto& semiMasker = logicalOperator->constCast<LogicalSemiMasker>();
    const auto inSchema = semiMasker.getChild(0)->getSchema();
    auto prevOperator = mapOperator(logicalOperator->getChild(0).get());
    const auto tableIDs = semiMasker.getNodeTableIDs();
    table_id_map_t<std::vector<SemiMask*>> masksPerTable;
    for (auto tableID : tableIDs) {
        masksPerTable.insert({tableID, std::vector<SemiMask*>{}});
    }
    std::vector<std::string> operatorNames;
    auto anyMaskAttached = false;
    for (auto& op : semiMasker.getTargetOperators()) {
        auto it = logicalOpToPhysicalOpMap.find(op);
        if (it == logicalOpToPhysicalOpMap.end()) {
            // The target has no physical operator: it was fused into its parent (e.g. an
            // ice-disk rel scan absorbing a bound-node scan, #1068) and unmapped. There
            // is nothing to attach the mask to, so skip the target.
            continue;
        }
        const auto physicalOp = it->second;
        operatorNames.push_back(PhysicalOperatorUtils::operatorToString(physicalOp));
        switch (physicalOp->getOperatorType()) {
        case PhysicalOperatorType::SCAN_NODE_TABLE: {
            DASSERT(semiMasker.getTargetType() == SemiMaskTargetType::SCAN_NODE);
            if (auto* scan = dynamic_cast<ScanNodeTable*>(physicalOp)) {
                anyMaskAttached |= initMask(masksPerTable, scan->getSemiMasks());
            }
        } break;
        case PhysicalOperatorType::SCAN_REL_TABLE:
        case PhysicalOperatorType::PACKED_EXTEND: {
            DASSERT(semiMasker.getTargetType() == SemiMaskTargetType::EXTEND_NBR_NODE);
            // Both physical types map to either concrete class: mapExtend assigns
            // SCAN_REL_TABLE to the generic (multi-rel) extend and PACKED_EXTEND to
            // the packed one, so e.g. a multi-rel packed extend is a ScanMultiRelTable
            // carrying the PACKED_EXTEND type. Dispatch on the concrete class rather
            // than the physical type.
            if (auto multiRel = dynamic_cast<ScanMultiRelTable*>(physicalOp)) {
                anyMaskAttached |= initMask(masksPerTable, multiRel->getNbrNodeMasks());
            } else if (auto scanRel = dynamic_cast<ScanRelTable*>(physicalOp)) {
                anyMaskAttached |= initMask(masksPerTable, scanRel->getNbrNodeMasks());
            }
        } break;
        case PhysicalOperatorType::TABLE_FUNCTION_CALL: {
            auto sharedState = physicalOp->ptrCast<TableFunctionCall>()->getSharedState();
            switch (semiMasker.getTargetType()) {
            case SemiMaskTargetType::GDS_GRAPH_NODE: {
                auto funcSharedState = sharedState->ptrCast<function::GDSFuncSharedState>();
                anyMaskAttached |=
                    initMask(masksPerTable, funcSharedState->getGraphNodeMaskMap()->getMasks());
            } break;
            case SemiMaskTargetType::SCAN_NODE: {
                auto tableFunc = physicalOp->ptrCast<TableFunctionCall>();
                anyMaskAttached |=
                    initMask(masksPerTable, tableFunc->getSharedState()->getSemiMasks());
            } break;
            default:
                UNREACHABLE_CODE;
            }
        } break;
        case PhysicalOperatorType::RECURSIVE_EXTEND: {
            auto sharedState = physicalOp->ptrCast<RecursiveExtend>()->getSharedState();
            NodeOffsetMaskMap* maskMap = nullptr;
            switch (semiMasker.getTargetType()) {
            case SemiMaskTargetType::RECURSIVE_EXTEND_INPUT_NODE: {
                maskMap = sharedState->getInputNodeMaskMap();
            } break;
            case SemiMaskTargetType::RECURSIVE_EXTEND_OUTPUT_NODE: {
                maskMap = sharedState->getOutputNodeMaskMap();
            } break;
            case SemiMaskTargetType::RECURSIVE_EXTEND_PATH_NODE: {
                maskMap = sharedState->getPathNodeMaskMap();
            } break;
            default:
                UNREACHABLE_CODE;
            }
            DASSERT(maskMap != nullptr);
            anyMaskAttached |= initMask(masksPerTable, maskMap->getMasks());
        } break;
        default:
            // Custom extension-provided physical operators may not support semi-masks.
            break;
        }
    }
    auto keyPos = DataPos(inSchema->getExpressionPos(*semiMasker.getKey()));
    if (!anyMaskAttached) {
        // No target could take the mask (all fused away). The masker would be a pure
        // pass-through, so drop it and keep the child plan as is.
        return prevOperator;
    }
    auto sharedState = std::make_shared<SemiMaskerSharedState>(std::move(masksPerTable));
    auto printInfo = std::make_unique<SemiMaskerPrintInfo>(operatorNames);
    switch (semiMasker.getKeyType()) {
    case SemiMaskKeyType::NODE: {
        if (tableIDs.size() > 1) {
            return std::make_unique<MultiTableSemiMasker>(keyPos, sharedState,
                std::move(prevOperator), getOperatorID(), std::move(printInfo));
        } else {
            return std::make_unique<SingleTableSemiMasker>(keyPos, sharedState,
                std::move(prevOperator), getOperatorID(), std::move(printInfo));
        }
    }
    case SemiMaskKeyType::PATH: {
        auto& extraInfo = semiMasker.getExtraKeyInfo()->constCast<ExtraPathKeyInfo>();
        if (tableIDs.size() > 1) {
            return std::make_unique<PathMultipleTableSemiMasker>(keyPos, sharedState,
                std::move(prevOperator), getOperatorID(), std::move(printInfo),
                extraInfo.direction);
        } else {
            return std::make_unique<PathSingleTableSemiMasker>(keyPos, sharedState,
                std::move(prevOperator), getOperatorID(), std::move(printInfo),
                extraInfo.direction);
        }
    }
    case SemiMaskKeyType::NODE_ID_LIST: {
        auto& extraInfo = semiMasker.getExtraKeyInfo()->constCast<ExtraNodeIDListKeyInfo>();
        auto srcIDPos = getDataPos(*extraInfo.srcNodeID, *inSchema);
        auto dstIDPos = getDataPos(*extraInfo.dstNodeID, *inSchema);
        if (tableIDs.size() > 1) {
            return std::make_unique<NodeIDsMultipleTableSemiMasker>(keyPos, srcIDPos, dstIDPos,
                sharedState, std::move(prevOperator), getOperatorID(), std::move(printInfo));
        } else {
            return std::make_unique<NodeIDsSingleTableSemiMasker>(keyPos, srcIDPos, dstIDPos,
                sharedState, std::move(prevOperator), getOperatorID(), std::move(printInfo));
        }
    }
    default:
        UNREACHABLE_CODE;
    }
}

} // namespace processor
} // namespace lbug
