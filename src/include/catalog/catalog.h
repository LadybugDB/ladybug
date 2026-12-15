#pragma once

#include <atomic>
#include <shared_mutex>

#include "catalog/catalog_entry/function_catalog_entry.h"
#include "catalog/catalog_entry/graph_catalog_entry.h"
#include "catalog/catalog_entry/scalar_macro_catalog_entry.h"
#include "catalog/catalog_set.h"
#include "common/cast.h"
#include "function/function.h"
#include "storage/storage_manager.h"

namespace lbug::main {
struct DBConfig;
} // namespace lbug::main

namespace lbug {
namespace main {
class AttachedDatabase;
class AttachedLbugDatabase;
class ClientContext;
} // namespace main

namespace parser {
struct DropInfo;
} // namespace parser

namespace planner {
class LogicalCopyFrom;
class LogicalDelete;
class LogicalExtend;
class LogicalInsert;
class LogicalMerge;
class LogicalScanNodeTable;
class LogicalSetProperty;
} // namespace planner

namespace processor {
class PhysicalOperator;
class PlanMapper;
} // namespace processor

namespace binder {
struct BoundAlterInfo;
struct BoundCreateTableInfo;
struct BoundCreateSequenceInfo;
} // namespace binder

namespace common {
class VirtualFileSystem;
} // namespace common

namespace function {
struct ScalarMacroFunction;
} // namespace function

namespace storage {
class WAL;
} // namespace storage

namespace transaction {
class StorageTransaction;
class Transaction;
} // namespace transaction

namespace catalog {
class TableCatalogEntry;
class NodeTableCatalogEntry;
class RelGroupCatalogEntry;
class FunctionCatalogEntry;
class SequenceCatalogEntry;
class IndexCatalogEntry;
class ConstraintCatalogEntry;

template<typename T>
concept TableCatalogEntryType =
    std::is_same_v<T, NodeTableCatalogEntry> || std::is_same_v<T, RelGroupCatalogEntry>;

class LBUG_API Catalog {
    friend class main::AttachedLbugDatabase;

public:
    Catalog();
    virtual ~Catalog() = default;

    static Catalog* Get(const main::ClientContext& context);

    // ----------------------------- Tables ----------------------------

    // Check if table entry exists.
    virtual bool containsTable(const transaction::Transaction* transaction,
        const std::string& tableName, bool useInternal = true) const;
    virtual bool containsTable(const transaction::Transaction* transaction,
        common::table_id_t tableID, bool useInternal = true) const;
    // Get table entry with name.
    virtual TableCatalogEntry* getTableCatalogEntry(const transaction::Transaction* transaction,
        const std::string& tableName, bool useInternal = true) const;
    // Get table entry with id.
    virtual TableCatalogEntry* getTableCatalogEntry(const transaction::Transaction* transaction,
        common::table_id_t tableID) const;
    // Calls `read` with the newest version-chain head for a table OID, bypassing transaction
    // visibility (see CatalogSet::readHeadEntryOfOID). The head is null when no chain head
    // carries the OID, and may be a deleted tombstone or a non-table entry.
    void readLatestTableEntry(common::table_id_t tableID,
        const std::function<void(const CatalogEntry*)>& read) const;
    NodeTableCatalogEntry* getPartitionParentForWrite(transaction::Transaction* transaction,
        common::table_id_t tableID);
    // Get all node table entries.
    virtual std::vector<NodeTableCatalogEntry*> getNodeTableEntries(
        const transaction::Transaction* transaction, bool useInternal = true) const;
    // Get all rel table entries.
    virtual std::vector<RelGroupCatalogEntry*> getRelGroupEntries(
        const transaction::Transaction* transaction, bool useInternal = true) const;
    // Get all table entries.
    virtual std::vector<TableCatalogEntry*> getTableEntries(
        const transaction::Transaction* transaction, bool useInternal = true) const;

    // ---------------------- Extension DDL & DML Hooks -----------------------
    // Back-reference to the owning AttachedDatabase (nullptr for native/graph catalogs).
    main::AttachedDatabase* getAttachedDatabase() const { return attachedDatabase; }
    void setAttachedDatabase(main::AttachedDatabase* db) { attachedDatabase = db; }
    // Convenience helpers for extension catalogs to obtain their StorageTransaction from
    // Ladybug's active Transaction.
    transaction::StorageTransaction* tryGetStorageTransaction(
        const transaction::Transaction* transaction) const;
    transaction::StorageTransaction& getStorageTransaction(
        const transaction::Transaction* transaction) const;

    // Extension-owned DDL hooks (invoked for attached databases with ownsCatalog() == true).
    virtual CatalogEntry* createTable(main::ClientContext& context,
        transaction::StorageTransaction& transaction, const binder::BoundCreateTableInfo& info);
    virtual void dropTable(main::ClientContext& context,
        transaction::StorageTransaction& transaction, const parser::DropInfo& dropInfo);
    virtual void alterTable(main::ClientContext& context,
        transaction::StorageTransaction& transaction, const binder::BoundAlterInfo& alterInfo);

    // Extension-owned Scan & DML planning hooks (DuckDB-style, invoked by PlanMapper).
    virtual std::unique_ptr<processor::PhysicalOperator> planScanNodeTable(
        processor::PlanMapper& mapper, const planner::LogicalScanNodeTable& scan);
    virtual std::unique_ptr<processor::PhysicalOperator> planExtend(processor::PlanMapper& mapper,
        const planner::LogicalExtend& extend,
        std::unique_ptr<processor::PhysicalOperator> prevOperator);
    virtual std::unique_ptr<processor::PhysicalOperator> planInsert(processor::PlanMapper& mapper,
        const planner::LogicalInsert& insert,
        std::unique_ptr<processor::PhysicalOperator> prevOperator);
    virtual std::unique_ptr<processor::PhysicalOperator> planSetProperty(
        processor::PlanMapper& mapper, const planner::LogicalSetProperty& setProperty,
        std::unique_ptr<processor::PhysicalOperator> prevOperator);
    virtual std::unique_ptr<processor::PhysicalOperator> planDelete(processor::PlanMapper& mapper,
        const planner::LogicalDelete& del,
        std::unique_ptr<processor::PhysicalOperator> prevOperator);
    virtual std::unique_ptr<processor::PhysicalOperator> planMerge(processor::PlanMapper& mapper,
        const planner::LogicalMerge& merge,
        std::unique_ptr<processor::PhysicalOperator> prevOperator);
    virtual std::unique_ptr<processor::PhysicalOperator> planCopyFrom(processor::PlanMapper& mapper,
        const planner::LogicalCopyFrom& copyFrom,
        std::unique_ptr<processor::PhysicalOperator> prevOperator);

    // Create table catalog entry.
    CatalogEntry* createTableEntry(transaction::Transaction* transaction,
        const binder::BoundCreateTableInfo& info);
    // Drop table entry and all indices within the table.
    void dropTableEntryAndIndex(transaction::Transaction* transaction, const std::string& name);
    // Drop table entry with id.
    void dropTableEntry(transaction::Transaction* transaction, common::table_id_t tableID);
    // Drop table entry.
    void dropTableEntry(transaction::Transaction* transaction, const TableCatalogEntry* entry);
    // Alter table entry.
    void alterTableEntry(transaction::Transaction* transaction, const binder::BoundAlterInfo& info);

    // Add table entry (for extensions).
    void addTableEntry(std::unique_ptr<TableCatalogEntry> entry);
    // Same, but as part of `transaction`: the entry is undone on rollback and becomes
    // visible at commit. Not logged to the WAL (shadow entries are not persisted).
    void addTableEntry(transaction::Transaction* transaction,
        std::unique_ptr<TableCatalogEntry> entry);

    // ----------------------------- Sequences ----------------------------

    // Check if sequence entry exists.
    bool containsSequence(const transaction::Transaction* transaction,
        const std::string& name) const;
    // Get sequence entry with name.
    SequenceCatalogEntry* getSequenceEntry(const transaction::Transaction* transaction,
        const std::string& sequenceName, bool useInternalSeq = true) const;
    // Get sequence entry with id.
    SequenceCatalogEntry* getSequenceEntry(const transaction::Transaction* transaction,
        common::sequence_id_t sequenceID) const;
    // Get all sequence entries.
    std::vector<SequenceCatalogEntry*> getSequenceEntries(
        const transaction::Transaction* transaction) const;

    // Create sequence entry.
    common::sequence_id_t createSequence(transaction::Transaction* transaction,
        const binder::BoundCreateSequenceInfo& info);
    // Drop sequence entry with name.
    void dropSequence(transaction::Transaction* transaction, const std::string& name);
    // Drop sequence entry with id.
    void dropSequence(transaction::Transaction* transaction, common::sequence_id_t sequenceID);

    // ----------------------------- Types ----------------------------

    // Check if type entry exists.
    bool containsType(const transaction::Transaction* transaction, const std::string& name) const;
    // Get type entry with name.
    common::LogicalType getType(const transaction::Transaction*, const std::string& name) const;

    // Create type entry.
    void createType(transaction::Transaction* transaction, std::string name,
        common::LogicalType type);

    // ----------------------------- Indexes ----------------------------

    // Check if index exists for given table and name
    bool containsIndex(const transaction::Transaction* transaction, common::table_id_t tableID,
        const std::string& indexName) const;
    // Check if index exists for given table and property
    bool containsIndex(const transaction::Transaction* transaction, common::table_id_t tableID,
        common::property_id_t propertyID) const;
    // Check if there is any unloaded index for given table and property
    bool containsUnloadedIndex(const transaction::Transaction* transaction,
        common::table_id_t tableID, common::property_id_t propertyID) const;
    // Get index entry with name.
    IndexCatalogEntry* getIndex(const transaction::Transaction* transaction,
        common::table_id_t tableID, const std::string& indexName) const;
    // Get all index entries.
    std::vector<IndexCatalogEntry*> getIndexEntries(
        const transaction::Transaction* transaction) const;
    // Get all index entries for given table
    std::vector<IndexCatalogEntry*> getIndexEntries(const transaction::Transaction* transaction,
        common::table_id_t tableID) const;

    // Create index entry.
    common::oid_t createIndex(transaction::Transaction* transaction,
        std::unique_ptr<CatalogEntry> indexCatalogEntry, bool skipLoggingToWAL = false);
    // ----------------------------- Constraints ----------------------------

    // Check if a constraint with the given name exists.
    bool containsConstraint(const transaction::Transaction* transaction,
        const std::string& name) const;
    // Get constraint entry with name.
    ConstraintCatalogEntry* getConstraint(const transaction::Transaction* transaction,
        const std::string& name) const;
    // Get all constraint entries.
    std::vector<ConstraintCatalogEntry*> getConstraintEntries(
        const transaction::Transaction* transaction) const;
    // Get all constraint entries for given table.
    std::vector<ConstraintCatalogEntry*> getConstraintEntries(
        const transaction::Transaction* transaction, common::table_id_t tableID) const;
    // Returns true if another transaction created a constraint on `tableID` after
    // `transaction`'s snapshot (committed or uncommitted).
    bool hasUnseenLatestConstraint(const transaction::Transaction* transaction,
        common::table_id_t tableID) const;

    // Create constraint entry.
    common::oid_t createConstraint(transaction::Transaction* transaction,
        std::unique_ptr<CatalogEntry> constraintCatalogEntry, bool skipLoggingToWAL = false);
    // Drop all constraint entries within a table.
    void dropAllConstraints(transaction::Transaction* transaction, common::table_id_t tableID);
    // Drop constraint entry with name.
    void dropConstraint(transaction::Transaction* transaction, const std::string& name);
    void dropConstraintByOID(transaction::Transaction* transaction, common::oid_t constraintOID);
    // Drop all index entries within a table.
    void dropAllIndexes(transaction::Transaction* transaction, common::table_id_t tableID);
    // Drop index entry with name.
    void dropIndex(transaction::Transaction* transaction, common::table_id_t tableID,
        const std::string& indexName) const;
    void dropIndex(transaction::Transaction* transaction, common::oid_t indexOID);

    // ----------------------------- Functions ----------------------------

    // Check if function exists.
    bool containsFunction(const transaction::Transaction* transaction, const std::string& name,
        bool useInternal = false) const;
    // Get function entry by name.
    // Note we cannot cast to FunctionEntry here because result could also be a MacroEntry.
    CatalogEntry* getFunctionEntry(const transaction::Transaction* transaction,
        const std::string& name, bool useInternal = false) const;
    // Get all function entries.
    std::vector<FunctionCatalogEntry*> getFunctionEntries(
        const transaction::Transaction* transaction) const;

    // Get all macro entries.
    std::vector<ScalarMacroCatalogEntry*> getMacroEntries(
        const transaction::Transaction* transaction) const;

    // Add function with name.
    void addFunction(transaction::Transaction* transaction, CatalogEntryType entryType,
        std::string name, function::function_set functionSet, bool isInternal = false);
    // Drop function with name.
    void dropFunction(transaction::Transaction* transaction, const std::string& name);

    // ----------------------------- Macro ----------------------------

    // Macro names are stored uppercased (see bindCreateMacro). containsMacro and dropMacro
    // uppercase the given name the same way; the catalog set itself only folds ASCII letters.
    bool containsMacro(const transaction::Transaction* transaction,
        const std::string& macroName) const;
    // Takes the stored (uppercased) name.
    void addScalarMacroFunction(transaction::Transaction* transaction, std::string name,
        std::unique_ptr<function::ScalarMacroFunction> macro);
    ScalarMacroCatalogEntry* getScalarMacroCatalogEntry(const transaction::Transaction* transaction,
        lbug::common::oid_t MacroID) const;
    void dropMacroEntry(transaction::Transaction* transaction, const lbug::common::oid_t macroID);
    void dropMacroEntry(transaction::Transaction* transaction,
        const ScalarMacroCatalogEntry* entry);
    // Takes the stored (uppercased) name.
    function::ScalarMacroFunction* getScalarMacroFunction(
        const transaction::Transaction* transaction, const std::string& name) const;
    std::vector<std::string> getMacroNames(const transaction::Transaction* transaction) const;
    void dropMacro(transaction::Transaction* transaction, std::string& name);

    // ----------------------------- Graphs ----------------------------

    // Check if graph entry exists.
    bool containsGraph(const transaction::Transaction* transaction,
        const std::string& graphName) const;
    // Get graph entry with name.
    GraphCatalogEntry* getGraphEntry(const transaction::Transaction* transaction,
        const std::string& graphName) const;
    // Get all graph entries.
    std::vector<GraphCatalogEntry*> getGraphEntries(
        const transaction::Transaction* transaction) const;
    // The next graph-entry OID this catalog would assign. Replay compares recorded
    // GRAPH_ENTRY IDs against the value from before the replay pass: IDs at or above
    // it were assigned after the last checkpoint and shift during recovery, while IDs
    // below it belong to persisted entries and stay stable.
    common::oid_t peekNextGraphOID() const { return graphs->peekNextOID(); }

    // Create graph entry.
    void createGraph(transaction::Transaction* transaction, std::string name, bool isAnyGraph);
    // Drop graph entry with name.
    void dropGraph(transaction::Transaction* transaction, const std::string& name);

    void incrementVersion() {
        version.fetch_add(1, std::memory_order_relaxed);
        if (globalPlanVersionCounter != nullptr) {
            globalPlanVersionCounter->fetch_add(1, std::memory_order_release);
        }
    }
    uint64_t getVersion() const { return version.load(std::memory_order_relaxed); }
    // Returns the number of catalog changes committed since the last checkpoint.
    // Use this for user-visible version numbers (e.g. CALL catalog_version()).
    uint64_t getVersionSinceCheckpoint() const {
        return version.load(std::memory_order_relaxed) - lastCheckpointVersion;
    }
    bool changedSinceLastCheckpoint() const {
        return version.load(std::memory_order_relaxed) != lastCheckpointVersion ||
               columnIDsVersion.load(std::memory_order_relaxed) != lastCheckpointColumnIDsVersion;
    }
    void resetVersion() { resetVersion(version.load(std::memory_order_relaxed)); }
    void resetVersion(uint64_t checkpointedVersion) {
        lastCheckpointVersion = checkpointedVersion;
        // Compaction renumbers slots during checkpoint, after the catalog-version snapshot.
        // Post-checkpoint cleanup still holds the write gate and records the IDs just persisted.
        lastCheckpointColumnIDsVersion = columnIDsVersion.load(std::memory_order_relaxed);
    }
    // Bumped when a checkpoint renumbers column IDs: no definition changes, so version stays.
    void incrementColumnIDsVersion() {
        columnIDsVersion.fetch_add(1, std::memory_order_relaxed);
        if (globalPlanVersionCounter != nullptr) {
            globalPlanVersionCounter->fetch_add(1, std::memory_order_release);
        }
    }
    void setGlobalPlanVersionCounter(std::atomic<uint64_t>* counter) {
        globalPlanVersionCounter = counter;
    }
    // Changes whenever a bound plan may be stale: after a catalog change or a renumbering.
    // The sum is exact, not a hash: both counters only ever increase (resetVersion touches
    // lastCheckpointVersion only), so it changes iff either counter does and equality implies
    // both are unchanged.
    uint64_t getPlanVersion() const {
        return getVersion() + columnIDsVersion.load(std::memory_order_relaxed);
    }

    void setCatalogName(const std::string& name) { catalogName = name; }
    std::string getCatalogName() const { return catalogName; }

    // Function entries are database-global: built-ins are registered into every
    // catalog at construction, but extension functions only into the main
    // catalog. Per-graph catalogs point at the main catalog so function lookup
    // still resolves extension functions while the session is on a non-main
    // graph (see Catalog::getFunctionEntry).
    void setFunctionFallback(Catalog* fallback) { functionFallback = fallback; }

    storage::StorageManager* getStorageManager() const { return storageManager.get(); }
    void setStorageManager(std::unique_ptr<storage::StorageManager> sm) {
        storageManager = std::move(sm);
    }

    void serialize(common::Serializer& ser) const;
    void serializeSnapshot(common::Serializer& ser, common::transaction_t snapshotTS) const;
    // hasGraphs is false for files written before 0.15.0, which end at internalFunctions. It has
    // no default: a caller that reads a `graphs` set from such a file parses stale bytes.
    void deserialize(common::Deserializer& deSer, bool hasGraphs);

    size_t pruneObsoleteVersions(common::transaction_t horizon);
    size_t getTotalVersionChainNodes() const;

    template<class TARGET>
    TARGET* ptrCast() {
        return common::dynamic_cast_checked<TARGET*>(this);
    }

private:
    void initCatalogSets();
    void registerBuiltInFunctions();
    void registerBuiltInTypes();

    CatalogEntry* createNodeTableEntry(transaction::Transaction* transaction,
        const binder::BoundCreateTableInfo& info);
    CatalogEntry* createRelGroupEntry(transaction::Transaction* transaction,
        const binder::BoundCreateTableInfo& info);

    void createSerialSequence(transaction::Transaction* transaction, const TableCatalogEntry* entry,
        bool isInternal);
    void dropSerialSequence(transaction::Transaction* transaction, const TableCatalogEntry* entry);

    // Every node table (including partition subgraphs) is backed by a GraphCatalogEntry so that
    // SHOW_GRAPHS lists it. The subgraph is implied by the table's own WAL create/drop record and
    // is therefore created with WAL logging skipped; CHECKPOINT serializes it with the `graphs`
    // catalog set, and WAL replay recreates it through createNodeTableEntry.
    void createNodeTableSubgraph(transaction::Transaction* transaction,
        const std::string& tableName);
    void dropNodeTableSubgraph(transaction::Transaction* transaction, const std::string& tableName);

    template<TableCatalogEntryType T>
    std::vector<T*> getTableEntries(const transaction::Transaction* transaction, bool useInternal,
        CatalogEntryType entryType) const;

protected:
    std::unique_ptr<CatalogSet> tables;

private:
    std::unique_ptr<CatalogSet> sequences;
    std::unique_ptr<CatalogSet> functions;
    std::unique_ptr<CatalogSet> types;
    std::unique_ptr<CatalogSet> indexes;
    std::unique_ptr<CatalogSet> constraints;
    std::unique_ptr<CatalogSet> macros;
    std::unique_ptr<CatalogSet> internalTables;
    std::unique_ptr<CatalogSet> internalSequences;
    std::unique_ptr<CatalogSet> internalFunctions;
    std::unique_ptr<CatalogSet> graphs;

    // incremented whenever a change is made to the catalog
    // reset to lastCheckpointVersion at the end of each checkpoint
    std::atomic<uint64_t> version;
    uint64_t lastCheckpointVersion = 0;
    std::atomic<uint64_t> columnIDsVersion{0};
    uint64_t lastCheckpointColumnIDsVersion = 0;
    std::string catalogName;
    std::unique_ptr<storage::StorageManager> storageManager;
    // Main catalog for function lookup (nullptr for the main catalog itself).
    Catalog* functionFallback = nullptr;
    // Database-wide monotonic plan version counter (owned by Database; nullptr for standalone
    // catalogs). Bumped whenever version or columnIDsVersion increments. Appended at END for ABI.
    std::atomic<uint64_t>* globalPlanVersionCounter = nullptr;
    // Owning AttachedDatabase for extension/attached catalogs (nullptr for native/graph).
    main::AttachedDatabase* attachedDatabase = nullptr;

protected:
    // Synchronizes CatalogExtension::invalidateCache() replacing `tables` against concurrent
    // readers/writers on `tables`. Appended at END for ABI safety.
    mutable std::shared_mutex tablesSwapMtx;
};

} // namespace catalog
} // namespace lbug
