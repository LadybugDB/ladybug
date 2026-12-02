#include "planner/operator/scan/logical_query_primary_key_lookup.h"

#include "binder/expression_visitor.h"
#include "planner/operator/factorization/flatten_resolver.h"

namespace lbug {
namespace planner {

// The group the lookup writes its node ID and properties into must be the group the key is read
// from: the physical operator drives the child through that group's DataChunkState and zips the
// key's selection against it, so a mismatch means it reads an empty selection and emits nothing.
//
// `outputGroupPos` records the key's group as it was when this operator was created. That index
// does not survive the plan below being rebuilt -- joining a correlated MATCH underneath it
// renumbers the groups -- so it is only a fallback here. Resolving the group from the schema we
// actually have keeps the two in step however the plan was assembled.
f_group_pos LogicalQueryPrimaryKeyLookup::resolveOutputGroupPos() const {
    auto analyzer = GroupDependencyAnalyzer(false /* collectDependentExpr */, *schema);
    analyzer.visit(key);
    const auto dependentGroups = analyzer.getDependentGroups();
    if (dependentGroups.size() == 1) {
        return *dependentGroups.begin();
    }
    return outputGroupPos;
}

f_group_pos_set LogicalQueryPrimaryKeyLookup::getGroupsPosToFlatten(
    const std::shared_ptr<binder::Expression>& key, bool batchKeys, const Schema& childSchema) {
    if (!batchKeys) {
        return FlattenAll::getGroupsPosToFlatten(key, childSchema);
    }
    auto analyzer = GroupDependencyAnalyzer(false /* collectDependentExpr */, childSchema);
    analyzer.visit(key);
    // The lookup writes into the key's group, so it needs exactly one. A volatile key (e.g.
    // random(), nextval()) must be evaluated once per row, which an unflat vector cannot
    // guarantee.
    if (analyzer.getDependentGroups().size() != 1 || binder::ExpressionVisitor::isVolatile(*key)) {
        return FlattenAll::getGroupsPosToFlatten(analyzer.getDependentGroups(), childSchema);
    }
    // Only the groups the key's own evaluation requires flat; the key's group stays unflat
    // unless it is one of them.
    return analyzer.getRequiredFlatGroups();
}

void LogicalQueryPrimaryKeyLookup::computeFactorizedSchema() {
    copyChildSchema(0);
    const auto groupPos = resolveOutputGroupPos();
    // Lookup joins reuse an already-bound node ID as the key (key and nodeID share the
    // same unique name), and properties may already be bound by the outer plan. Like hash
    // joins on node IDs, allow repeats and keep the existing group in that case.
    schema->insertToGroupAndScopeMayRepeat(nodeID, groupPos);
    for (auto& property : properties) {
        schema->insertToGroupAndScopeMayRepeat(property, groupPos);
    }
}

void LogicalQueryPrimaryKeyLookup::computeFlatSchema() {
    copyChildSchema(0);
    schema->insertToGroupAndScopeMayRepeat(nodeID, 0);
    for (auto& property : properties) {
        schema->insertToGroupAndScopeMayRepeat(property, 0);
    }
}

} // namespace planner
} // namespace lbug
