#pragma once

#include <cstdint>
#include <string>

#include "common/enums/path_semantic.h"

namespace lbug {
namespace main {

// Scope of statements for which the cached-physical-plan fast path (see
// CachedPreparedStatement::physicalPlanCache) may be used when a parameterized prepared
// statement is re-executed. This is a safety valve for latent state-reuse bugs in the plan
// cache: setting it to READS, WRITES or NONE trades the optimization for protection.
enum class CachedPreparedStatementScope {
    READS = 0,  // cache and reuse plans of read-only statements only
    WRITES = 1, // cache and reuse plans of write statements only
    BOTH = 2,   // cache and reuse plans of reads and writes
    NONE = 3,   // disable plan caching entirely (re-map the plan on every execution)
};

struct CachedPreparedStatementScopeUtils {
    // Parses one of [READS, WRITES, BOTH, NONE] (case-insensitive); throws a
    // RuntimeException otherwise. Defined in settings.cpp.
    static CachedPreparedStatementScope fromString(const std::string& str);
    static std::string toString(CachedPreparedStatementScope scope);
};

// Scope of statements for which node groups are split into sub-node-group morsels
// (see ScanNodeTableSharedState). Safety valve for latent bugs in the sub-morsel path:
// setting it to WRITES, BOTH or NONE trades the optimization for protection.
// READS (default) keeps the fast path for read-only statements only.
enum class SubNodeGroupMorselScope {
    READS = 0,  // split morsels for read-only statements only
    WRITES = 1, // split morsels for write statements only
    BOTH = 2,   // split morsels for reads and writes
    NONE = 3,   // disable sub-node-group morsels entirely
};

struct SubNodeGroupMorselScopeUtils {
    // Parses one of [READS, WRITES, BOTH, NONE] (case-insensitive); throws a
    // RuntimeException otherwise. Defined in settings.cpp.
    static SubNodeGroupMorselScope fromString(const std::string& str);
    static std::string toString(SubNodeGroupMorselScope scope);
};

struct ClientConfigDefault {
    // 0 means timeout is disabled by default.
    static constexpr uint64_t TIMEOUT_IN_MS = 0;
    static constexpr uint32_t VAR_LENGTH_MAX_DEPTH = 30;
    static constexpr uint64_t SPARSE_FRONTIER_THRESHOLD = 1000;
    static constexpr bool ENABLE_SEMI_MASK = true;
    static constexpr bool ENABLE_ZONE_MAP = true;
    static constexpr bool ENABLE_PROGRESS_BAR = false;
    static constexpr uint64_t SHOW_PROGRESS_AFTER = 1000;
    static constexpr common::PathSemantic RECURSIVE_PATTERN_SEMANTIC = common::PathSemantic::WALK;
    static constexpr uint32_t RECURSIVE_PATTERN_FACTOR = 100;
    static constexpr bool DISABLE_MAP_KEY_CHECK = true;
    static constexpr uint64_t WARNING_LIMIT = 8 * 1024;
    static constexpr bool ENABLE_PLAN_OPTIMIZER = true;
    static constexpr bool ENABLE_INTERNAL_CATALOG = false;
    static constexpr bool ENABLE_PACKED_PATH_EXTEND = false;
    // Statement kinds for which the cached-physical-plan fast path is enabled.
    // BOTH preserves the historical behaviour (all parameterized statements).
    static constexpr CachedPreparedStatementScope CACHED_PREPARED_STATEMENT_SCOPE =
        CachedPreparedStatementScope::BOTH;
    // Statement kinds for which node groups are split into sub-node-group morsels.
    // READS keeps the optimization for read-only statements while disabling it for writes.
    static constexpr SubNodeGroupMorselScope SUB_NODE_GROUP_MORSEL_SCOPE =
        SubNodeGroupMorselScope::READS;
    // Memory budget (in bytes) for the in-memory primary-key uniqueness buffer used when COPY-ing
    // into a primary-key node table that has no hash index. Once the buffer exceeds this budget it
    // is sorted and spilled to disk as a sorted run; cross-run duplicates are detected during a
    // streaming merge in finalize(). 0 disables spilling (unbounded in-memory buffer, legacy
    // behaviour) which may OOM on tables larger than RAM.
    static constexpr uint64_t PK_VALIDATOR_SPILL_THRESHOLD = 8ull * 1024 * 1024 * 1024;
};

struct ClientConfig {
    // System home directory.
    std::string homeDirectory;
    // File search path.
    std::string fileSearchPath;
    // If using semi mask in join.
    bool enableSemiMask = ClientConfigDefault::ENABLE_SEMI_MASK;
    // If using zone map in scan.
    bool enableZoneMap = ClientConfigDefault::ENABLE_ZONE_MAP;
    // Number of threads for execution.
    uint64_t numThreads = 1;
    // Timeout (milliseconds).
    uint64_t timeoutInMS = ClientConfigDefault::TIMEOUT_IN_MS;
    // Variable length maximum depth.
    uint32_t varLengthMaxDepth = ClientConfigDefault::VAR_LENGTH_MAX_DEPTH;
    // Minimum frontier size before switching to dense; nonzero values also require
    // at least 1% of the graph's node-offset scan space. Zero forces dense execution.
    uint64_t sparseFrontierThreshold = ClientConfigDefault::SPARSE_FRONTIER_THRESHOLD;
    // If using progress bar.
    bool enableProgressBar = ClientConfigDefault::ENABLE_PROGRESS_BAR;
    // time before displaying progress bar
    uint64_t showProgressAfter = ClientConfigDefault::SHOW_PROGRESS_AFTER;
    // Semantic for recursive pattern, can be either WALK, TRAIL, ACYCLIC
    common::PathSemantic recursivePatternSemantic = ClientConfigDefault::RECURSIVE_PATTERN_SEMANTIC;
    // Scale factor for recursive pattern cardinality estimation.
    uint32_t recursivePatternCardinalityScaleFactor = ClientConfigDefault::RECURSIVE_PATTERN_FACTOR;
    // Maximum number of cached warnings
    uint64_t warningLimit = ClientConfigDefault::WARNING_LIMIT;
    bool disableMapKeyCheck = ClientConfigDefault::DISABLE_MAP_KEY_CHECK;
    // If enable plan optimizer
    bool enablePlanOptimizer = ClientConfigDefault::ENABLE_PLAN_OPTIMIZER;
    // If use internal catalog during binding
    bool enableInternalCatalog = ClientConfigDefault::ENABLE_INTERNAL_CATALOG;
    // If planning packed sibling path extensions.
    bool enablePackedPathExtend = ClientConfigDefault::ENABLE_PACKED_PATH_EXTEND;
    // Memory budget (bytes) for the no-hash-index COPY primary-key validator before it spills
    // sorted runs to disk. See ClientConfigDefault::PK_VALIDATOR_SPILL_THRESHOLD.
    uint64_t pkValidatorSpillThreshold = ClientConfigDefault::PK_VALIDATOR_SPILL_THRESHOLD;
    // Which statement kinds may reuse a cached physical plan when a parameterized prepared
    // statement is re-executed. See CachedPreparedStatementScope for the safety rationale.
    CachedPreparedStatementScope cachedPreparedStatementScope =
        ClientConfigDefault::CACHED_PREPARED_STATEMENT_SCOPE;
    // Which statement kinds may split node groups into sub-node-group morsels.
    // See SubNodeGroupMorselScope for the safety rationale.
    SubNodeGroupMorselScope subNodeGroupMorselScope =
        ClientConfigDefault::SUB_NODE_GROUP_MORSEL_SCOPE;
};

} // namespace main
} // namespace lbug
