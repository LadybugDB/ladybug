#include "processor/operator/ddl/create_index.h"

#include <cstdlib>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "processor/execution_context.h"
#include "storage/index/art_index.h"
#include "storage/index/hash_index.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "storage/wal/local_wal.h"
#include <format>

using namespace lbug::catalog;
using namespace lbug::common;

namespace lbug {
namespace processor {

static constexpr uint64_t DEFAULT_CREATE_INDEX_WAL_THRESHOLD = 256ull * 1024 * 1024;

static uint64_t getCreateIndexWalThreshold() {
    const auto* threshold = std::getenv("LBUG_CREATE_INDEX_WAL_THRESHOLD"); // NOLINT(*-mt-unsafe)
    if (threshold == nullptr || threshold[0] == '\0') {
        return DEFAULT_CREATE_INDEX_WAL_THRESHOLD;
    }
    char* end = nullptr;
    const auto parsed = std::strtoull(threshold, &end, 10);
    if (end == threshold || *end != '\0') {
        return DEFAULT_CREATE_INDEX_WAL_THRESHOLD;
    }
    return parsed;
}

static std::string getExistingIndexName(Catalog* catalog, transaction::Transaction* transaction,
    common::table_id_t tableID, common::property_id_t propertyID) {
    for (auto* indexEntry : catalog->getIndexEntries(transaction, tableID)) {
        if (indexEntry->containsPropertyID(propertyID)) {
            return indexEntry->getIndexName();
        }
    }
    return "";
}

void CreateIndex::executeInternal(ExecutionContext* context) {
    auto clientContext = context->clientContext;
    auto catalog = Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto memoryManager = storage::MemoryManager::Get(*clientContext);
    auto storageManager = storage::StorageManager::Get(*clientContext);
    const auto indexNameExists = catalog->containsIndex(transaction, info.tableID, info.indexName);
    const auto indexedPropertyExists =
        catalog->containsIndex(transaction, info.tableID, info.propertyID);
    if (indexNameExists || indexedPropertyExists) {
        const auto existingIndexName = indexNameExists ? info.indexName :
                                                         getExistingIndexName(catalog, transaction,
                                                             info.tableID, info.propertyID);
        switch (info.onConflict) {
        case ConflictAction::ON_CONFLICT_DO_NOTHING: {
            appendMessage(std::format("Index {} already exists.", existingIndexName),
                memoryManager);
            return;
        }
        case ConflictAction::ON_CONFLICT_THROW: {
            throw BinderException(existingIndexName + " already exists in catalog.");
        }
        default:
            UNREACHABLE_CODE;
        }
    }
    auto* table = storageManager->getTable(info.tableID)->ptrCast<storage::NodeTable>();
    const auto storageIndexNameExists = table->getIndex(transaction, info.indexName).has_value();
    auto* existingPKIndex = table->tryGetPrimaryKeyIndex(transaction);
    auto storagePKIndexExists = existingPKIndex != nullptr;
    const auto canCreatePhysicalIndex =
        !storageIndexNameExists && (!info.isPrimary || !storagePKIndexExists);
    auto indexTypeOptional = storageManager->getIndexType(info.indexType);
    if (!indexTypeOptional.has_value()) {
        throw BinderException(std::format("Index type {} does not exist.", info.indexType));
    }
    const auto& indexType = indexTypeOptional.value().get();
    if (info.isPrimary && storagePKIndexExists &&
        existingPKIndex->getIndexInfo().indexType != indexType.typeName) {
        throw BinderException(std::format(
            "Cannot create {} index because the table already has a {} primary-key index.",
            indexType.typeName, existingPKIndex->getIndexInfo().indexType));
    }
    std::unique_ptr<storage::Index> builtIndex;
    if (canCreatePhysicalIndex) {
        storage::IndexInfo indexInfo{info.indexName, indexType.typeName, info.tableID,
            {info.columnID}, {info.keyDataType}, info.isPrimary,
            indexType.definitionType == storage::IndexDefinitionType::BUILTIN};
        if (StringUtils::caseInsensitiveEquals(indexType.typeName,
                storage::PrimaryKeyIndex::getIndexType().typeName)) {
            builtIndex = storage::PrimaryKeyIndex::createNewIndex(std::move(indexInfo),
                storageManager->isInMemory(), *memoryManager,
                *storageManager->getDataFH()->getPageManager(), &storageManager->getShadowFile());
        } else if (StringUtils::caseInsensitiveEquals(indexType.typeName,
                       storage::ArtPrimaryKeyIndex::getIndexType().typeName)) {
            builtIndex = storage::ArtPrimaryKeyIndex::createNewIndex(std::move(indexInfo));
        } else {
            throw BinderException(
                std::format("Index type {} is not supported by CREATE INDEX.", indexType.typeName));
        }
        // Build before touching catalog or table so build failures leave zero side effects.
        table->buildIndex(clientContext, *builtIndex, context->queryID);
        storagePKIndexExists = storagePKIndexExists || info.isPrimary;
    }
    if (!storageIndexNameExists) {
        const auto isArtIndex = StringUtils::caseInsensitiveEquals(indexType.typeName,
            storage::ArtPrimaryKeyIndex::getIndexType().typeName);
        bool useCheckpointInsteadOfWAL = false;
        if (transaction->shouldLogToWAL() && isArtIndex) {
            auto* physicalIndex = builtIndex != nullptr ?
                                      builtIndex.get() :
                                      table->getIndex(transaction, info.indexName).value();
            const auto treeSize =
                physicalIndex->cast<storage::ArtPrimaryKeyIndex>().getSerializedTreeSize();
            useCheckpointInsteadOfWAL = treeSize > getCreateIndexWalThreshold();
        }
        const auto indexOID = catalog->createIndex(transaction,
            std::make_unique<IndexCatalogEntry>(indexType.typeName, info.tableID, info.indexName,
                std::vector<property_id_t>{info.propertyID},
                std::make_unique<BuiltinIndexAuxInfo>()),
            transaction->shouldLogToWAL() && isArtIndex && !useCheckpointInsteadOfWAL);
        if (builtIndex != nullptr) {
            table->addIndex(transaction, indexOID, std::move(builtIndex));
        }
        if (useCheckpointInsteadOfWAL) {
            transaction->setForceCheckpoint();
        } else if (transaction->shouldLogToWAL() && isArtIndex) {
            auto physicalIndex = table->getIndex(transaction, info.indexName);
            DASSERT(physicalIndex.has_value());
            auto treeBytes =
                physicalIndex.value()->cast<storage::ArtPrimaryKeyIndex>().serializeTreeToBytes();
            auto* indexEntry = catalog->getIndex(transaction, info.tableID, info.indexName);
            transaction->getLocalWAL().logCreateIndexRecord(indexEntry->getOwningCatalogName(),
                indexEntry, physicalIndex.value()->getIndexInfo(), std::move(treeBytes));
        }
        appendMessage(std::format("Index {} has been created.", info.indexName), memoryManager);
        return;
    }
    if (storageIndexNameExists) {
        switch (info.onConflict) {
        case ConflictAction::ON_CONFLICT_DO_NOTHING: {
            appendMessage(std::format("Index {} already exists.", info.indexName), memoryManager);
            return;
        }
        case ConflictAction::ON_CONFLICT_THROW: {
            throw BinderException(info.indexName + " already exists in catalog.");
        }
        default:
            UNREACHABLE_CODE;
        }
    }
}

} // namespace processor
} // namespace lbug
