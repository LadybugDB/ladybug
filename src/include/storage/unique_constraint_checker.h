#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/data_chunk/data_chunk.h"
#include "common/enums/rel_direction.h"
#include "common/types/types.h"

namespace lbug {
namespace catalog {
class ConstraintCatalogEntry;
class TableCatalogEntry;
} // namespace catalog
namespace common {
class ValueVector;
} // namespace common
namespace main {
class ClientContext;
}
namespace transaction {
class Transaction;
}
namespace storage {
class ArtPrimaryKeyIndex;
class CSRNodeGroup;
enum class CSRNodeGroupScanSource : uint8_t;
class InMemChunkedCSRNodeGroup;
class InMemChunkedNodeGroup;
class NodeTable;
struct NodeTableScanState;
class RelTable;
class StorageManager;
class Table;
struct TableScanState;
struct InMemChunkedCSRHeader;

struct NodeDeleteConstraintHelper;
struct RelDeleteConstraintHelper;
struct RelDetachDeleteConstraintHelper;

// ART-index-backed UNIQUE constraint enforcement for node tables and rel groups.
//
// Each UNIQUE constraint is backed by a committed ArtPrimaryKeyIndex (owned by
// StorageManager, keyed by ConstraintCatalogEntry OID) plus a transaction-local
// overlay in LocalStorage (handling uncommitted inserts, uncommitted deletes,
// staged DDL, bulk COPY, rollback, and commit-time rechecks).
//
// Key parts are table properties plus, on rel groups, the `src`/`dst` endpoints.
// NULL is treated as distinct (SQL semantics): any row with NULL in a constrained
// part never conflicts and is not inserted into the ART.
struct UniqueConstraintChecker {
    // One bound key part in constraint order.
    struct ResolvedPart {
        enum class Kind : uint8_t { PROPERTY, SRC, DST };

        Kind kind = Kind::PROPERTY;
        // Storage column to scan. PROPERTY: the property's storage column; DST: the
        // neighbour-ID column; SRC: INVALID (taken from the bound node instead).
        common::column_id_t scanColumnID = common::INVALID_COLUMN_ID;
        // Position of the property in the table's current property list, for indexing
        // insert-state vectors (which are positionally aligned, unlike storage column
        // IDs which can hold gaps after DROP COLUMN). Unused for SRC/DST.
        uint32_t propertyPosition = common::INVALID_COLUMN_ID;
    };

    struct PendingDeleteKeys {
        struct Entry {
            common::oid_t constraintOID = common::INVALID_OID;
            std::string constraintName;
            std::vector<uint8_t> key;
        };
        StorageManager* storageManager = nullptr;
        std::vector<Entry> entries;

        bool empty() const { return entries.empty(); }
    };

    // Helper attached to RelTable::detachDelete / detachDeleteBatch scans so deleted edges'
    // constrained property columns are read in the same CSR pass without extra scans.
    using RelDetachDeleteHelper = RelDetachDeleteConstraintHelper;

    // Resolve a constraint's key parts against the current table schema.
    static std::vector<ResolvedPart> resolveParts(catalog::TableCatalogEntry* tableEntry,
        const catalog::ConstraintCatalogEntry* constraint);
    static std::vector<ResolvedPart> resolveParts(catalog::TableCatalogEntry* tableEntry,
        const std::vector<common::property_id_t>& propertyIDs);

    // Build a populated ART index for a node table or rel group constraint in one scan.
    // Throws on the first duplicate when failOnDuplicate is true.
    // When `recordEndpointDeltaConstraintOID != INVALID_OID`, uncommitted rel keys referencing
    // uncommitted local node offsets (>= MAX_NUM_ROWS_IN_TABLE) are recorded into LocalStorage
    // with EndpointRemapPatches instead of baking un-remapped MAX offsets into the base ART.
    static std::unique_ptr<ArtPrimaryKeyIndex> buildConstraintIndex(main::ClientContext* context,
        catalog::TableCatalogEntry* tableEntry, const std::vector<ResolvedPart>& parts,
        const std::string& constraintName, bool includeUncommitted = true,
        bool failOnDuplicate = true, const transaction::Transaction* overrideTxn = nullptr,
        common::oid_t recordEndpointDeltaConstraintOID = common::INVALID_OID);

    // Build any missing constraint ART indexes once at database open (after WAL replay and
    // before user transactions), reading committed storage only (for v52/v53 databases).
    static void buildMissingConstraintIndexesOnOpen(main::ClientContext& clientContext);

    // Look up the effective ART index for a constraint (staged DDL in LocalStorage, else
    // committed StorageManager index).
    static ArtPrimaryKeyIndex* getConstraintIndex(main::ClientContext* context,
        const catalog::ConstraintCatalogEntry* constraint);

    // Rebuild all constraint ART indexes on a table / rel group (used after DROP FROM..TO).
    static void rebuildTableConstraintIndexes(main::ClientContext* context,
        catalog::TableCatalogEntry* tableEntry, bool stageInLocalStorage = true);

    // Single-row insert check (read-only: does not mutate delta). O(|key|) via ART + delta.
    static void checkInsert(main::ClientContext* context, Table* table,
        const std::vector<common::ValueVector*>& propertyVectors,
        const common::ValueVector* srcNodeIDVector = nullptr,
        const common::ValueVector* dstNodeIDVector = nullptr);

    // Record a succeeded single-row insert into the transaction's local constraint delta.
    // Runs on normal writes AND WAL recovery so the committed ART stays in sync after replay.
    static void recordInsert(main::ClientContext* context, Table* table,
        const std::vector<common::ValueVector*>& propertyVectors,
        const common::ValueVector* srcNodeIDVector = nullptr,
        const common::ValueVector* dstNodeIDVector = nullptr);

    // Capture keys of a node about to be deleted (reusing `helper` when supplied), then commit
    // them to the delta iff the storage delete succeeded.
    static PendingDeleteKeys prepareNodeDelete(main::ClientContext* context, NodeTable* table,
        common::offset_t nodeOffset, NodeDeleteConstraintHelper* helper = nullptr);
    static void commitPreparedDelete(main::ClientContext* context, PendingDeleteKeys&& pending);

    // COPY FROM hooks: validate & record only the newly copied rows into the transaction's
    // bulk ART delta without re-scanning pre-existing rows or other pair tables.
    static void checkAndRecordNodeBatchInsert(main::ClientContext* context, NodeTable* table,
        const InMemChunkedNodeGroup& chunkedGroup,
        const std::vector<common::column_id_t>& insertColumnIDs,
        const std::vector<common::idx_t>& outputDataColumns, common::offset_t numRowsWritten);
    static void checkAndRecordNodeRangeInsert(main::ClientContext* context, NodeTable* table,
        common::offset_t startOffset, common::offset_t endOffset);
    static void checkAndRecordRelBatchInsert(main::ClientContext* context, RelTable* relTable,
        const InMemChunkedCSRNodeGroup& chunkedGroup, const InMemChunkedCSRHeader& csrHeader,
        common::offset_t startNodeOffset, common::offset_t numNodes,
        const std::vector<common::column_id_t>& insertColumnIDs,
        const std::vector<common::idx_t>& outputDataColumns);
};

// Reusable per-operator state for node deletes on constrained tables (avoids per-row schema
// resolution and DataChunk / scan state allocations).
struct NodeDeleteConstraintHelper {
    struct Spec {
        common::oid_t constraintOID = common::INVALID_OID;
        std::string constraintName;
        std::vector<common::idx_t> partIndices;
    };

    NodeTable* table = nullptr;
    StorageManager* storageManager = nullptr;
    common::table_id_t tableID = common::INVALID_TABLE_ID;
    std::vector<common::column_id_t> uniqueColIDs;
    std::vector<Spec> specs;
    std::optional<common::DataChunk> chunk;
    std::vector<common::ValueVector*> outVectors;
    std::unique_ptr<common::ValueVector> nodeIDVec;
    std::unique_ptr<NodeTableScanState> committedScanState;
    std::unique_ptr<NodeTableScanState> localScanState;
    bool localScanStateInitialized = false;
    std::vector<uint8_t> keyBuf;

    NodeDeleteConstraintHelper();
    ~NodeDeleteConstraintHelper();
    NodeDeleteConstraintHelper(NodeDeleteConstraintHelper&&) noexcept;
    NodeDeleteConstraintHelper& operator=(NodeDeleteConstraintHelper&&) noexcept;

    bool active() const { return !specs.empty(); }
    void init(main::ClientContext* clientContext, NodeTable* nodeTable);
    void captureNode(const transaction::Transaction* transaction, common::offset_t nodeOffset,
        UniqueConstraintChecker::PendingDeleteKeys& out);
};

// Reusable per-operator state for rel deletes on constrained rel groups (avoids per-row schema
// resolution, DataChunk allocation, and duplicate CSR forward-list scans).
struct RelDeleteConstraintHelper {
    struct Spec {
        common::oid_t constraintOID = common::INVALID_OID;
        std::string constraintName;
        std::vector<UniqueConstraintChecker::ResolvedPart> parts;
        std::vector<int64_t> propIdx;
    };

    RelTable* relTable = nullptr;
    StorageManager* storageManager = nullptr;
    std::vector<common::column_id_t> uniquePropCols;
    std::vector<uint32_t> uniquePropPositions;
    std::vector<Spec> specs;
    std::optional<common::DataChunk> propChunk;
    std::vector<common::ValueVector*> propVectors;
    std::unique_ptr<TableScanState> committedLookupState;
    std::unique_ptr<TableScanState> localLookupState;
    std::vector<uint8_t> keyBuf;

    RelDeleteConstraintHelper();
    ~RelDeleteConstraintHelper();
    RelDeleteConstraintHelper(RelDeleteConstraintHelper&&) noexcept;
    RelDeleteConstraintHelper& operator=(RelDeleteConstraintHelper&&) noexcept;

    bool active() const { return !specs.empty(); }
    bool needsPropertyLookup() const { return !uniquePropCols.empty(); }
    void init(main::ClientContext* clientContext, RelTable* relTable);
    void captureEndpointOnly(common::nodeID_t srcID, common::nodeID_t dstID,
        UniqueConstraintChecker::PendingDeleteKeys& out);
    void captureCommittedRow(const transaction::Transaction* transaction,
        const CSRNodeGroup& csrNodeGroup, CSRNodeGroupScanSource source,
        common::row_idx_t rowIdxInGroup, common::nodeID_t srcID, common::nodeID_t dstID,
        UniqueConstraintChecker::PendingDeleteKeys& out);
    void captureLocalRow(const transaction::Transaction* transaction, common::offset_t relOffset,
        common::nodeID_t srcID, common::nodeID_t dstID,
        UniqueConstraintChecker::PendingDeleteKeys& out);

private:
    void emitFromVectors(common::nodeID_t srcID, common::nodeID_t dstID,
        UniqueConstraintChecker::PendingDeleteKeys& out);
};

struct RelDetachDeleteConstraintHelper {
    struct ConstraintSpec {
        common::oid_t constraintOID = common::INVALID_OID;
        std::string constraintName;
        std::vector<UniqueConstraintChecker::ResolvedPart> parts;
        // For each part: index into extraVectors if Kind::PROPERTY, else -1.
        std::vector<int64_t> extraVectorIdx;
    };

    StorageManager* storageManager = nullptr;
    main::ClientContext* context = nullptr;
    std::vector<common::column_id_t> extraColumnIDs;
    std::vector<std::unique_ptr<common::ValueVector>> extraVectors;
    std::vector<ConstraintSpec> specs;

    bool active() const { return !specs.empty(); }
    void init(main::ClientContext* clientContext, RelTable* relTable,
        common::RelDataDirection direction, std::shared_ptr<common::DataChunkState> outChunkState);
    void appendScanColumnsAndVectors(std::vector<common::column_id_t>& columnIDs,
        std::vector<common::ValueVector*>& outVectors) const;
    void recordDeletedEdge(const common::ValueVector& boundNodeIDVector,
        const common::ValueVector& nbrNodeIDVector, common::sel_t edgePos,
        common::RelDataDirection direction) const;
};

} // namespace storage
} // namespace lbug
