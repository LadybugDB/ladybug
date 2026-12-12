# Selection vectors and boolean `select`

A `DataChunkState` carries a `SelectionVector`: the positions of the rows of the chunk that are still alive. A state is either *unflat* (all selected rows are processed at once) or *flat* (the operator above iterates the chunk one row at a time; the selection then holds one position, which need not be 0).

Boolean expressions have two execution paths. `evaluate()` writes a BOOL result vector. `select()` writes the positions on which the expression is true straight into a selection vector, which is what filters use. This page is the contract of the select path.

## Entry points

There is one funnel, `ExpressionEvaluator::select(selVector, shouldSetSelVectorToFiltered)` (`src/expression_evaluator/expression_evaluator.cpp`). It calls the evaluator's `selectInternal`, which for scalar functions dispatches to the function's `selectFunc` (or to `execFunc` followed by `updateSelectedPos` when the function has none). Only the root of a predicate is selected; its children are evaluated. The exception is AND/OR: the right operand is not evaluated when the left one already decides the result.

The callers of `select`:

| Caller | `selVector` passed | On false |
|---|---|---|
| `Filter` | the selection of the chunk being filtered (the same object the operands' state points to) | restores the chunk's selection and fetches the next chunk |
| recursive rel predicates (`OnDiskGraphNbrScanState::InnerIterator::next`) | the selection of the scanned rel batch | keeps filtering that selection (semi mask, visibility) |
| `CaseExpressionEvaluator` (a WHEN condition) | a private scratch buffer | skips the branch |

`TopKBuffer` calls comparison `selectFunc`s directly. For unflat keys it passes a fresh buffer, which starts empty; for flat keys it reuses one buffer and does not read it.

## Contract

1. **Output only.** `selVector` is never read: neither its size nor its positions. When it aliases the operand state's selection (Filter, recursive rel predicates) the write is an in-place compaction of that selection; when it is a scratch buffer its old content is meaningless.
2. **Rows come from the operands.** The loop runs over the selection of an unflat operand's own state (`param->state->getSelVector()`), whether it is unfiltered or a filtered buffer. The planner guarantees that all unflat operands of one predicate share one state.
3. **Flat operands** are read at their own state's position, `state->getSelVector()[0]`. That is 0 for a value computed by an evaluator (it lives in a private one-row state) but can be any position for a column of a flattened chunk.
4. **All operands flat** (at run time). Return the boolean and do not touch `selVector`. A flat operand's position says nothing about the caller's rows; writing it would move the caller's flattened chunk to another row.
5. **Some operand unflat.** Write the selected positions (ascending, drawn from the driving selection) to `selVector.getMutableBuffer()`, call `selVector.setSelSize(n)` and return `n > 0`. Do not call `setToFiltered()`: the funnel switches an unfiltered `selVector` to its buffer when the caller asks for it (`shouldSetSelVectorToFiltered`).
6. **NULL is not selected.** Three-valued boolean operators select only rows whose result is true.
7. **False means no rows.** When `select` returns false for an unflat result, `selVector` has size 0, so a caller that keeps using the selection sees no rows. For a flat result a false return leaves the rows of `selVector` as they were, like a true one, and the caller must drop all of its rows.

"Flat result" in the funnel means that the evaluator's result state is flat at run time. The result state is fixed when the plan is mapped: an evaluator whose operands all belong to groups the plan treats as flat gets a private flat state. The contract assumes that the chunk of a group the plan treats as flat is also flat at run time whenever a `select` caller reads it, so a flat result means that rule 4 applies.

## Enforcement

`ExpressionEvaluator::select` sets the size to 0 when an unflat result returns false (always on), so implementations that return false early without writing (for example a comparison with a flat NULL operand) still satisfy rule 7.

A flat result leaves `selVector` unwritten. If the caller still asks for the switch and `selVector` is unfiltered, the switch would expose positions left in the buffer by an earlier batch. That takes a caller chunk that is unflat at run time under a flat result, which the assumption above excludes. As a guard, the funnel copies the current positions into the buffer (`makeDynamic()`) before the call, so the caller keeps its own rows.

With runtime checks (`-DENABLE_RUNTIME_CHECKS=TRUE` or a debug build) the funnel also asserts, in O(1), on what the caller sees after the call:

- flat result and true: `selVector` has the same size and first position as before. A callee that changes either under a flat result fails this, whether it breaks rule 4 or one of its operands is unflat at run time in a group the plan treats as flat (excluded by the assumption above);
- unflat result and true: `0 < size <=` the size of the result state's selection before the call.

Regression cases for the contract live in `test/test_files/function/select_contract.test`.
