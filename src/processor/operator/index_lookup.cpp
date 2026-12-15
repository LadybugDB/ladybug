#include "processor/operator/index_lookup.h"

#include <mutex>
#include <typeinfo>
#include <unordered_map>

#include "binder/expression/expression_util.h"
#include "common/assert.h"
#include "common/exception/message.h"
#include "common/type_utils.h"
#include "common/types/types.h"
#include "common/utils.h"
#include "common/vector/value_vector.h"
#include "main/client_context.h"
#include "processor/warning_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/hash_index.h"
#include "storage/index/in_mem_pk_hash_index.h"
#include "storage/shadow_file.h"
#include "storage/storage_utils.h"
#include "storage/table/node_group.h"
#include "storage/table/node_table.h"
#include "storage/table/table.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace processor {

namespace {

struct NoIndexLookupCacheImpl final : NoIndexLookupCache {
    void buildIfNeeded(NodeTable* nodeTable, transaction::Transaction* transaction,
        main::ClientContext* context) override {
        std::lock_guard lck{mtx};
        if (index != nullptr) {
            return;
        }
        table = nodeTable;
        trx = transaction;
        if (nodeTable->canUseInMemPKIndex()) {
            index = nodeTable->getOrBuildInMemPKIndex(transaction, context);
        }
        if (index == nullptr) {
            index = InMemPKHashIndex::build(*nodeTable, MemoryManager::Get(*context), transaction,
                context, 0 /* version */, transaction->getStartTS(),
                transaction->hasUncommittedNodeCopy(nodeTable));
        }
    }

    bool lookup(ValueVector* keyVector, sel_t pos, offset_t& result) const override {
        if (index == nullptr) {
            return false;
        }
        return index->lookup(keyVector, pos, result,
            [&](offset_t offset) { return table->isVisibleNoLock(trx, offset); });
    }

    std::mutex mtx;
    NodeTable* table = nullptr;
    transaction::Transaction* trx = nullptr;
    std::shared_ptr<InMemPKHashIndex> index;
};

std::shared_ptr<NoIndexLookupCache> createNoIndexLookupCache(const LogicalType&) {
    return std::make_shared<NoIndexLookupCacheImpl>();
}

std::optional<WarningSourceData> getWarningSourceData(
    const std::vector<ValueVector*>& warningDataVectors, sel_t pos) {
    std::optional<WarningSourceData> ret;
    if (!warningDataVectors.empty()) {
        ret.emplace(WarningSourceData::constructFromData(warningDataVectors,
            safeIntegerConversion<idx_t>(pos)));
    }
    return ret;
}

bool checkNullKey(ValueVector* keyVector, offset_t vectorOffset,
    BatchInsertErrorHandler* errorHandler, const std::vector<ValueVector*>& warningDataVectors) {
    bool isNull = keyVector->isNull(vectorOffset);
    if (isNull) {
        errorHandler->handleError(ExceptionMessage::nullPKException(),
            getWarningSourceData(warningDataVectors, vectorOffset));
    }
    return !isNull;
}

struct OffsetVectorManager {
    OffsetVectorManager(ValueVector* resultVector, BatchInsertErrorHandler* errorHandler)
        : ignoreErrors(errorHandler->getIgnoreErrors()), resultVector(resultVector),
          insertOffset(0) {
        // if we are ignoring errors we may need to filter the output sel vector
        if (ignoreErrors) {
            resultVector->state->getSelVectorUnsafe().setToFiltered();
        }
    }

    ~OffsetVectorManager() {
        if (ignoreErrors) {
            resultVector->state->getSelVectorUnsafe().setSelSize(insertOffset);
        }
    }

    void insertEntry(offset_t entry, sel_t posInKeyVector) {
        auto* offsets = reinterpret_cast<offset_t*>(resultVector->getData());
        offsets[posInKeyVector] = entry;
        if (ignoreErrors) {
            // if the lookup was successful we may add the current entry to the output selection
            resultVector->state->getSelVectorUnsafe()[insertOffset] = posInKeyVector;
        }
        ++insertOffset;
    }

    bool ignoreErrors;
    ValueVector* resultVector;

    offset_t insertOffset;
};

template<bool hasNoNullsGuarantee>
void fillOffsetArraysFromVectorInternal(transaction::Transaction* transaction,
    const IndexLookupInfo& info, ValueVector* keyVector, ValueVector* resultVector,
    const std::vector<ValueVector*>& warningDataVectors, BatchInsertErrorHandler* errorHandler,
    const sel_t* selVector, sel_t numKeys) {
    TypeUtils::visit(
        keyVector->dataType.getPhysicalType(),
        [&]<IndexHashable T>(T) {
            OffsetVectorManager resultManager{resultVector, errorHandler};
            // Resolve the primary-key index once and take one paired-read lock for the whole batch
            // instead of one per key. Index lookups only run in write transactions, which a
            // checkpoint apply waits out, so the scope cannot delay one.
            const auto target = info.nodeTable->getPKLookupTarget(transaction);
            storage::ShadowFile::PairedReadScope pkReads{target.pairedReadShadowFile};
            // Non-native tables (Arrow, IceDisk, extensions) may override the virtual lookupPK;
            // only a plain NodeTable can take the resolved target.
            const auto isNativeTable = typeid(*info.nodeTable) == typeid(storage::NodeTable);
            for (sel_t i = 0u; i < numKeys; i++) {
                auto pos = selVector ? selVector[i] : i;
                if constexpr (!hasNoNullsGuarantee) {
                    if (!checkNullKey(keyVector, pos, errorHandler, warningDataVectors)) {
                        continue;
                    }
                }
                offset_t lookupOffset = 0;
                auto found = info.noIndexLookupCache ?
                                 info.noIndexLookupCache->lookup(keyVector, pos, lookupOffset) :
                                 false;
                if (!found) {
                    found = isNativeTable ?
                                info.nodeTable->lookupPKWithTarget(transaction, target, keyVector,
                                    pos, lookupOffset) :
                                info.nodeTable->lookupPK(transaction, keyVector, pos, lookupOffset);
                }
                if (!found) {
                    errorHandler->handleError(ExceptionMessage::nonExistentPKException(
                                                  keyVector->getAsValue(pos)->toString()),
                        getWarningSourceData(warningDataVectors, pos));
                } else {
                    resultManager.insertEntry(lookupOffset, pos);
                }
            }
        },
        [&](auto) { UNREACHABLE_CODE; });
}

template<bool hasNoNullsGuarantee>
void fillOffsetArraysFromVector(transaction::Transaction* transaction, const IndexLookupInfo& info,
    ValueVector* keyVector, ValueVector* resultVector,
    const std::vector<ValueVector*>& warningDataVectors, BatchInsertErrorHandler* errorHandler) {
    DASSERT(resultVector->dataType.getPhysicalType() == PhysicalTypeID::INT64);
    auto& selVector = keyVector->state->getSelVector();
    auto numKeys = selVector.getSelSize();
    if (selVector.isUnfiltered()) {
        // Fast path: selection vector is unfiltered - pass a null selection vector
        fillOffsetArraysFromVectorInternal<hasNoNullsGuarantee>(transaction, info, keyVector,
            resultVector, warningDataVectors, errorHandler, nullptr /* selVector */, numKeys);
    } else {
        // Filtered case: copy selection positions since we may modify the selection vector
        std::vector<sel_t> lookupPos(numKeys);
        for (idx_t i = 0; i < numKeys; ++i) {
            lookupPos[i] = selVector[i];
        }
        fillOffsetArraysFromVectorInternal<hasNoNullsGuarantee>(transaction, info, keyVector,
            resultVector, warningDataVectors, errorHandler, lookupPos.data(), numKeys);
    }
}
} // namespace

std::string IndexLookupPrintInfo::toString() const {
    std::string result = "Indexes: ";
    result += binder::ExpressionUtil::toString(expressions);
    return result;
}

IndexLookup::IndexLookup(std::vector<IndexLookupInfo> infos,
    std::vector<DataPos> warningDataVectorPos, std::unique_ptr<PhysicalOperator> child, idx_t id,
    std::unique_ptr<OPPrintInfo> printInfo)
    : PhysicalOperator{type_, std::move(child), id, std::move(printInfo)}, infos{std::move(infos)},
      warningDataVectorPos{std::move(warningDataVectorPos)} {}

// Runs once per execution on the plan's operator, before the worker copies are made, so all
// workers share one cache. Each execution gets a new cache, so a pooled plan never reuses a map
// built from an earlier state of the node table; finalizeInternal drops the last reference when
// the pipeline ends.
void IndexLookup::initGlobalStateInternal(ExecutionContext* context) {
    std::unordered_map<NodeTable*, std::shared_ptr<NoIndexLookupCache>> noIndexLookupCaches;
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    for (auto& info : infos) {
        info.noIndexLookupCache = nullptr;
        if (info.nodeTable->tryGetPrimaryKeyIndex(transaction)) {
            continue;
        }
        if (info.nodeTable->canUseInMemPKIndex()) {
            info.nodeTable->getOrBuildInMemPKIndex(transaction, context->clientContext);
            continue;
        }
        auto& cache = noIndexLookupCaches[info.nodeTable];
        if (!cache) {
            cache = createNoIndexLookupCache(
                info.nodeTable->getColumn(info.nodeTable->getPKColumnID()).getDataType());
            cache->buildIfNeeded(info.nodeTable, transaction, context->clientContext);
        }
        info.noIndexLookupCache = cache;
    }
}

void IndexLookup::finalizeInternal(ExecutionContext* /*context*/) {
    for (auto& info : infos) {
        info.noIndexLookupCache.reset();
    }
}

bool IndexLookup::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    for (auto& info : infos) {
        info.keyEvaluator->evaluate();
        lookup(transaction::Transaction::Get(*context->clientContext), info);
    }
    localState->errorHandler->flushStoredErrors();
    return true;
}

void IndexLookup::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    auto errorHandler = std::make_unique<BatchInsertErrorHandler>(context,
        WarningContext::Get(*context->clientContext)->getIgnoreErrorsOption());
    localState = std::make_unique<IndexLookupLocalState>(std::move(errorHandler));
    for (auto& pos : warningDataVectorPos) {
        localState->warningDataVectors.push_back(resultSet->getValueVector(pos).get());
    }
    for (auto& info : infos) {
        info.keyEvaluator->init(*resultSet, context->clientContext);
        if (info.noIndexLookupCache) {
            info.noIndexLookupCache->buildIfNeeded(info.nodeTable,
                transaction::Transaction::Get(*context->clientContext), context->clientContext);
        }
    }
}

void IndexLookup::lookup(transaction::Transaction* transaction, const IndexLookupInfo& info) {
    auto keyVector = info.keyEvaluator->resultVector.get();
    auto resultVector = resultSet->getValueVector(info.resultVectorPos).get();

    if (keyVector->hasNoNullsGuarantee()) {
        fillOffsetArraysFromVector<true>(transaction, info, keyVector, resultVector,
            localState->warningDataVectors, localState->errorHandler.get());
    } else {
        fillOffsetArraysFromVector<false>(transaction, info, keyVector, resultVector,
            localState->warningDataVectors, localState->errorHandler.get());
    }
}

} // namespace processor
} // namespace lbug
