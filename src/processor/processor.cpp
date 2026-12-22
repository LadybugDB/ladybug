#include "processor/processor.h"

#include <memory>
#include <unordered_map>
#include <vector>

#include "common/task_system/progress_bar.h"
#include "common/usdt.h"
#include "main/client_context.h"
#include "main/query_result.h"
#include "processor/operator/sink.h"
#include "processor/physical_plan.h"
#include "processor/processor_task.h"
#include "processor/result/result_set.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace processor {

namespace {

void narrowSingleMorselScan(Task* task) {
    if (auto* processorTask = dynamic_cast<ProcessorTask*>(task)) {
        processorTask->narrowToSingleMorselSource();
    }
}

// Indirection that lets a thread's TLS destructor clean up its pool slot without keeping a raw
// pointer to a ResultSetPool that may already have been destroyed with its database.
struct ResultSetPoolLiveness {
    explicit ResultSetPoolLiveness(ResultSetPool* pool) : pool{pool} {}

    std::mutex mtx;
    ResultSetPool* pool;
};

struct ResultSetPoolRegistry {
    std::mutex mtx;
    std::unordered_map<const ResultSetPool*, std::shared_ptr<ResultSetPoolLiveness>> pools;
};

ResultSetPoolRegistry& getResultSetPoolRegistry() {
    // Intentionally leaked so thread-local destructors running during process teardown never
    // touch a destroyed registry.
    static auto* registry = new ResultSetPoolRegistry();
    return *registry;
}

std::shared_ptr<ResultSetPoolLiveness> getPoolLiveness(ResultSetPool* pool) {
    auto& registry = getResultSetPoolRegistry();
    std::lock_guard lock{registry.mtx};
    auto [it, inserted] = registry.pools.try_emplace(pool);
    if (inserted) {
        it->second = std::make_shared<ResultSetPoolLiveness>(pool);
    }
    return it->second;
}

std::shared_ptr<ResultSetPoolLiveness> detachPool(ResultSetPool* pool) {
    auto& registry = getResultSetPoolRegistry();
    std::lock_guard lock{registry.mtx};
    auto it = registry.pools.find(pool);
    if (it == registry.pools.end()) {
        return nullptr;
    }
    auto liveness = std::move(it->second);
    registry.pools.erase(it);
    return liveness;
}

// Bound the number of idle thread slots kept by the pool. A small set of alternating threads
// keeps its cached ResultSets for reuse, while thread churn cannot pin one ResultSet per thread
// until the database closes. Active slots (use_count > 1) are never evicted.
constexpr size_t MAX_IDLE_THREAD_SLOTS = 8;

} // namespace

struct ResultSetPoolThreadRegistration {
    struct Registration {
        const ResultSetPool* pool;
        std::thread::id threadID;
        std::weak_ptr<ResultSetPoolLiveness> liveness;
    };

    std::vector<Registration> registrations;

    void add(const ResultSetPool* pool, std::thread::id threadID,
        const std::shared_ptr<ResultSetPoolLiveness>& liveness) {
        for (auto it = registrations.begin(); it != registrations.end();) {
            if (it->liveness.expired()) {
                it = registrations.erase(it);
                continue;
            }
            if (it->pool == pool) {
                it->threadID = threadID;
                it->liveness = liveness;
                return;
            }
            ++it;
        }
        registrations.push_back({pool, threadID, liveness});
    }

    ~ResultSetPoolThreadRegistration() {
        for (auto& registration : registrations) {
            auto liveness = registration.liveness.lock();
            if (!liveness) {
                continue;
            }
            std::lock_guard lock{liveness->mtx};
            if (liveness->pool != nullptr) {
                liveness->pool->eraseThread(registration.threadID);
            }
        }
    }

    static ResultSetPoolThreadRegistration& get() {
        thread_local ResultSetPoolThreadRegistration registration;
        return registration;
    }
};

ResultSetPool::~ResultSetPool() {
    auto liveness = detachPool(this);
    if (liveness) {
        std::lock_guard livenessLock{liveness->mtx};
        liveness->pool = nullptr;
        std::lock_guard lock{mtx};
        entries.clear();
    } else {
        std::lock_guard lock{mtx};
        entries.clear();
    }
}

void ResultSetPool::eraseThread(std::thread::id threadID) {
    std::shared_ptr<ResultSet> discarded;
    {
        std::lock_guard lock{mtx};
        auto it = entries.find(threadID);
        if (it == entries.end()) {
            return;
        }
        discarded = std::move(it->second.resultSet);
        entries.erase(it);
    }
}

size_t ResultSetPool::getNumCachedThreadSlots() {
    std::lock_guard lock{mtx};
    return entries.size();
}

std::shared_ptr<ResultSet> ResultSetPool::getOrCreate(ResultSetDescriptor* descriptor,
    MemoryManager* memoryManager) {
    const auto threadID = std::this_thread::get_id();
    std::shared_ptr<ResultSet> reusable;
    bool hasEntry = false;
    {
        std::lock_guard lock{mtx};
        auto it = entries.find(threadID);
        if (it != entries.end()) {
            hasEntry = true;
            if (it->second.resultSet && it->second.descriptorID == descriptor->id) {
                reusable = it->second.resultSet;
            }
        }
    }
    if (reusable) {
        // Same prepared statement on this thread: reuse the allocation. Only this thread touches
        // its slot's ResultSet, so the reset happens after the lock is released.
        reusable->resetForReuse();
        return reusable;
    }
    // First time on this thread, or a different prepared statement: allocate fresh outside the
    // lock, then swap it in and release discarded ResultSets after unlocking.
    auto resultSet = std::make_shared<ResultSet>(descriptor, memoryManager);
    std::vector<std::shared_ptr<ResultSet>> discarded;
    {
        std::lock_guard lock{mtx};
        auto& entry = entries[threadID];
        if (entry.resultSet) {
            discarded.push_back(std::move(entry.resultSet));
        }
        entry.resultSet = resultSet;
        entry.descriptorID = descriptor->id;
        // Reclaim idle ResultSets cached for other threads once the pool grows past the cap. A
        // ResultSet with use_count > 1 is currently held by an executing task on its owning
        // thread (the pool holds the other reference) and must stay cached; use_count == 1 means
        // that thread is between tasks.
        for (auto it = entries.begin();
             entries.size() > MAX_IDLE_THREAD_SLOTS && it != entries.end();) {
            if (it->first != threadID && it->second.resultSet &&
                it->second.resultSet.use_count() == 1) {
                discarded.push_back(std::move(it->second.resultSet));
                it = entries.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!hasEntry) {
        auto liveness = getPoolLiveness(this);
        ResultSetPoolThreadRegistration::get().add(this, threadID, liveness);
    }
    return resultSet;
}

#if defined(__APPLE__)
QueryProcessor::QueryProcessor(uint64_t numThreads, uint32_t threadQos) {
    taskScheduler = std::make_unique<TaskScheduler>(numThreads, threadQos);
}
#else
QueryProcessor::QueryProcessor(uint64_t numThreads) {
    taskScheduler = std::make_unique<TaskScheduler>(numThreads);
}
#endif

std::unique_ptr<main::QueryResult> QueryProcessor::execute(PhysicalPlan* physicalPlan,
    ExecutionContext* context) {
    context->clientContext->registerQueryStart();
    struct Guard {
        main::ClientContext* ctx;
        ~Guard() { ctx->registerQueryEnd(); }
    } guard{context->clientContext};
    // USDT query_start/query_end bracket whole-query execution, mirroring the
    // WallClockTime span PROFILE reports on the root operator. RAII so the end
    // probe still fires if execution throws.
    struct USDTQueryGuard {
        uint64_t queryID;
        explicit USDTQueryGuard(uint64_t queryID) : queryID{queryID} {
            LBUG_USDT_QUERY_START(queryID);
        }
        ~USDTQueryGuard() { LBUG_USDT_QUERY_END(queryID); }
    } usdtGuard{context->queryID};
    auto lastOperator = physicalPlan->lastOperator.get();
    // The root pipeline(task) consists of operators and its prevOperator only, because we
    // expect to have linear plans. For binary operators, e.g., HashJoin, we  keep probe and its
    // prevOperator in the same pipeline, and decompose build and its prevOperator into another
    // one.
    auto sink = lastOperator->ptrCast<Sink>();
    auto task = std::make_shared<ProcessorTask>(sink, context);
    for (auto i = (int64_t)sink->getNumChildren() - 1; i >= 0; --i) {
        decomposePlanIntoTask(sink->getChild(i), task.get(), context);
    }
    initTask(task.get());
    auto progressBar = ProgressBar::Get(*context->clientContext);
    progressBar->startProgress(context->queryID);
    taskScheduler->scheduleTaskAndWaitOrError(task, context, false, narrowSingleMorselScan);
    progressBar->endProgress(context->queryID);
    return sink->getQueryResult();
}

void QueryProcessor::decomposePlanIntoTask(PhysicalOperator* op, Task* task,
    ExecutionContext* context) {
    if (op->isSource()) {
        ProgressBar::Get(*context->clientContext)->addPipeline();
    }
    if (op->isSink()) {
        auto childTask = std::make_unique<ProcessorTask>(dynamic_cast_checked<Sink*>(op), context);
        for (auto i = (int64_t)op->getNumChildren() - 1; i >= 0; --i) {
            decomposePlanIntoTask(op->getChild(i), childTask.get(), context);
        }
        task->addChildTask(std::move(childTask));
    } else {
        // Schedule the right most side (e.g., build side of the hash join) first.
        for (auto i = (int64_t)op->getNumChildren() - 1; i >= 0; --i) {
            decomposePlanIntoTask(op->getChild(i), task, context);
        }
    }
}

void QueryProcessor::initTask(Task* task) {
    auto processorTask = dynamic_cast_checked<ProcessorTask*>(task);
    PhysicalOperator* op = processorTask->sink;
    while (!op->isSource()) {
        if (!op->isParallel()) {
            task->setSingleThreadedTask();
        }
        op = op->getChild(0);
    }
    if (!op->isParallel()) {
        task->setSingleThreadedTask();
    }
    for (auto& child : task->children) {
        initTask(child.get());
    }
}

} // namespace processor
} // namespace lbug
