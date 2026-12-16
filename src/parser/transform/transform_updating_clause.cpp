#include "common/assert.h"
#include "function/utility/vector_utility_functions.h"
#include "parser/expression/parsed_function_expression.h"
#include "parser/expression/parsed_variable_expression.h"
#include "parser/query/updating_clause/delete_clause.h"
#include "parser/query/updating_clause/insert_clause.h"
#include "parser/query/updating_clause/merge_clause.h"
#include "parser/query/updating_clause/set_clause.h"
#include "parser/transformer.h"

namespace lbug {
namespace parser {

std::unique_ptr<UpdatingClause> Transformer::transformUpdatingClause(
    CypherParser::OC_UpdatingClauseContext& ctx) {
    if (ctx.oC_Create()) {
        return transformCreate(*ctx.oC_Create());
    } else if (ctx.oC_Merge()) {
        return transformMerge(*ctx.oC_Merge());
    } else if (ctx.oC_Set()) {
        return transformSet(*ctx.oC_Set());
    } else {
        DASSERT(ctx.oC_Delete());
        return transformDelete(*ctx.oC_Delete());
    }
}

std::unique_ptr<UpdatingClause> Transformer::transformCreate(CypherParser::OC_CreateContext& ctx) {
    return std::make_unique<InsertClause>(transformPattern(*ctx.oC_Pattern()));
}

std::unique_ptr<UpdatingClause> Transformer::transformMerge(CypherParser::OC_MergeContext& ctx) {
    auto mergeClause = std::make_unique<MergeClause>(transformPattern(*ctx.oC_Pattern()));
    for (auto& mergeActionCtx : ctx.oC_MergeAction()) {
        for (auto& setItem : transformSetItems(*mergeActionCtx->oC_Set())) {
            if (mergeActionCtx->MATCH()) {
                mergeClause->addOnMatchSetItems(std::move(setItem));
            } else {
                mergeClause->addOnCreateSetItems(std::move(setItem));
            }
        }
    }
    return mergeClause;
}

std::unique_ptr<UpdatingClause> Transformer::transformSet(CypherParser::OC_SetContext& ctx) {
    auto setClause = std::make_unique<SetClause>();
    for (auto& setItem : transformSetItems(ctx)) {
        setClause->addSetItem(std::move(setItem));
    }
    return setClause;
}

std::vector<parsed_expr_pair> Transformer::transformSetItems(CypherParser::OC_SetContext& ctx) {
    std::vector<parsed_expr_pair> setItems;
    if (ctx.iC_Properties()) {
        appendSetItems(*transformAtom(*ctx.oC_Atom()), *ctx.iC_Properties(), setItems);
        return setItems;
    }
    for (auto& setItem : ctx.oC_SetItem()) {
        if (setItem->iC_Properties()) {
            appendSetItems(*transformSetVariable(*setItem->oC_Variable()),
                *setItem->iC_Properties(), setItems);
        } else {
            setItems.push_back(transformSetItem(*setItem));
        }
    }
    return setItems;
}

// A map literal is one `pattern.key = value` item per key.
void Transformer::appendSetItems(const ParsedExpression& pattern,
    CypherParser::IC_PropertiesContext& ctx, std::vector<parsed_expr_pair>& setItems) {
    for (auto i = 0u; i < ctx.oC_PropertyKeyName().size(); ++i) {
        setItems.emplace_back(createPropertyExpression(*ctx.oC_PropertyKeyName(i), pattern.copy()),
            transformExpression(*ctx.oC_Expression(i)));
    }
}

std::unique_ptr<ParsedExpression> Transformer::transformSetVariable(
    CypherParser::OC_VariableContext& ctx) {
    return std::make_unique<ParsedVariableExpression>(transformVariable(ctx), ctx.getText());
}

parsed_expr_pair Transformer::transformSetItem(CypherParser::OC_SetItemContext& ctx) {
    if (ctx.oC_Variable()) {
        return make_pair(transformSetVariable(*ctx.oC_Variable()),
            transformExpression(*ctx.oC_Expression()));
    }
    auto property = transformProperty(*ctx.oC_PropertyExpression());
    auto value = transformExpression(*ctx.oC_Expression());
    if (ctx.iC_MergeOperator()) {
        // `n.p += value` sets the JSON property n.p to its value merged with `value`.
        value = std::make_unique<ParsedFunctionExpression>(function::JsonMergeIntoFunction::name,
            property->copy(), std::move(value), ctx.getText());
    }
    return make_pair(std::move(property), std::move(value));
}

std::unique_ptr<UpdatingClause> Transformer::transformDelete(CypherParser::OC_DeleteContext& ctx) {
    auto deleteClauseType =
        ctx.DETACH() ? common::DeleteNodeType::DETACH_DELETE : common::DeleteNodeType::DELETE;
    auto deleteClause = std::make_unique<DeleteClause>(deleteClauseType);
    for (auto& expression : ctx.oC_Expression()) {
        deleteClause->addExpression(transformExpression(*expression));
    }
    return deleteClause;
}

} // namespace parser
} // namespace lbug
