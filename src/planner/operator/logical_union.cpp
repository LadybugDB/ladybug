#include "planner/operator/logical_union.h"

#include <stdexcept>

#include "planner/operator/factorization/flatten_resolver.h"
#include "planner/operator/factorization/sink_util.h"

namespace lbug {
namespace planner {

f_group_pos_set LogicalUnion::getGroupsPosToFlatten(uint32_t childIdx) {
    f_group_pos_set groupsPos;
    if (childIdx >= children.size()) {
        return groupsPos;
    }
    auto childSchema = children[childIdx]->getSchema();
    if (childSchema == nullptr) {
        return groupsPos;
    }
    for (auto i = 0u; i < expressionsToUnion.size(); ++i) {
        if (requireFlatExpression(i)) {
            // Use the non-deduplicated projection list rather than the child schema's
            // expressionsInScope, which may be shorter when a child projects the same
            // expression more than once (e.g. RETURN b.age, b.age).
            DASSERT(childIdx < childProjections.size());
            if (childIdx >= childProjections.size() || i >= childProjections[childIdx].size()) {
                continue;
            }
            auto expression = childProjections[childIdx][i];
            if (expression == nullptr || !childSchema->isExpressionInScope(*expression)) {
                // Stale snapshot or alias (e.g. WITH a, a AS b) / recursive-extend
                // mismatch: no group to flatten in this child. See #1753.
                continue;
            }
            try {
                const auto pos = childSchema->getGroupPos(*expression);
                if (pos < childSchema->getNumGroups()) {
                    groupsPos.insert(pos);
                }
            } catch (const std::out_of_range&) {
                continue;
            }
        }
    }
    return FlattenAll::getGroupsPosToFlatten(groupsPos, *childSchema);
}

void LogicalUnion::computeFactorizedSchema() {
    auto firstChildSchema = children[0]->getSchema();
    createEmptySchema();
    SinkOperatorUtil::recomputeSchema(*firstChildSchema, firstChildSchema->getExpressionsInScope(),
        *schema);
}

void LogicalUnion::computeFlatSchema() {
    createEmptySchema();
    schema->createGroup();
    for (auto& expression : children[0]->getSchema()->getExpressionsInScope()) {
        schema->insertToGroupAndScope(expression, 0);
    }
}

std::unique_ptr<LogicalOperator> LogicalUnion::copy() {
    std::vector<std::shared_ptr<LogicalOperator>> copiedChildren;
    copiedChildren.reserve(getNumChildren());
    for (auto i = 0u; i < getNumChildren(); ++i) {
        copiedChildren.push_back(getChild(i)->copy());
    }
    auto result = make_unique<LogicalUnion>(expressionsToUnion, std::move(copiedChildren));
    result->setChildProjections(childProjections);
    return result;
}

bool LogicalUnion::requireFlatExpression(uint32_t expressionIdx) {
    for (auto childIdx = 0u; childIdx < children.size(); ++childIdx) {
        if (childIdx >= childProjections.size() ||
            expressionIdx >= childProjections[childIdx].size()) {
            // Defensive: the per-child projection snapshot should always match
            // expressionsToUnion in arity, but a stale snapshot (e.g. after an
            // optimizer rewrite) must not cause an out-of-bounds read that
            // crashes the process. Requiring flat is the safe fallback.
            return true;
        }
        auto childSchema = children[childIdx]->getSchema();
        if (childSchema == nullptr) {
            return true;
        }
        // Use the non-deduplicated projection list; indexing by unique name would not
        // work because different arms may have different expressions at the same
        // position (only types are validated to match).
        DASSERT(childIdx < childProjections.size());
        DASSERT(expressionIdx < childProjections[childIdx].size());
        auto expression = childProjections[childIdx][expressionIdx];
        if (expression == nullptr || !childSchema->isExpressionInScope(*expression)) {
            // Alias of another projected expression (WITH a, a AS b) or a
            // recursive-extend output missing from this arm's schema: requiring flat
            // is the safe fallback. See #1753.
            return true;
        }
        try {
            const auto pos = childSchema->getGroupPos(*expression);
            if (pos >= childSchema->getNumGroups()) {
                return true;
            }
            if (childSchema->getGroup(pos)->isFlat()) {
                return true;
            }
        } catch (const std::out_of_range&) {
            return true;
        }
    }
    return false;
}

} // namespace planner
} // namespace lbug
