#include <Common/ThreadStatus.h>

#include <Core/Settings.h>
#include <Interpreters/Context.h>
#include <base/getPageSize.h>
#include <Common/CurrentThread.h>
#include <Common/ErrnoException.h>
#include <Common/Exception.h>
#include <Common/MemoryTrackerBlockerInThread.h>
#include <Common/QueryProfiler.h>
#include <Common/SignalUnsafeMutationGuard.h>
#include <Common/ThreadProfileEvents.h>
#include <Common/logger_useful.h>
#include <Common/memory.h>
#include <Common/setThreadName.h>
#include <Common/PerCPUMemory.h>

#include <Poco/Logger.h>

#include <csignal>
#include <sys/mman.h>

/// Required for older Darwin builds, that lack definition of MAP_ANONYMOUS
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif


namespace DB
{
namespace ErrorCodes
{
    extern const int CANNOT_ALLOCATE_MEMORY;
}

#if !defined(SANITIZER)
namespace
{

constexpr bool guardPagesEnabled()
{
#ifdef DEBUG_OR_SANITIZER_BUILD
    return true;
#else
    return false;
#endif
}

/// For aarch64 16K is not enough (likely due to tons of registers)
constexpr size_t UNWIND_MINSIGSTKSZ = 32 << 10;

/// Alternative stack for signal handling.
///
/// This stack should not be located in the TLS (thread local storage), since:
/// - TLS locates data on the per-thread stack
/// - And in case of stack in the signal handler will grow too much,
///   it will start overwriting TLS storage
///   (and note, that it is not too small, due to StackTrace obtaining)
/// - Plus there is no way to determine TLS block size, yes there is
///   __pthread_get_minstack() in glibc, but it is private and hence not portable.
///
/// Also we should not use getStackSize() (pthread_attr_getstack()) since it
/// will return 8MB, and this is too huge for signal stack.
struct ThreadStack
{
    ThreadStack()
    {
        auto page_size = getPageSize();
        if constexpr (guardPagesEnabled())
        {
            /// Map the guarded stack as its own anonymous region rather than
            /// aligned_alloc()+mprotect() on the shared malloc arena. An mprotect(PROT_NONE)
            /// guard splits the arena's VMA, and restoring the page at ~ThreadStack() can fail
            /// with ENOMEM once vm.max_map_count is reached; a destructor must not throw.
            /// munmap() of the whole region does not grow the VMA count, so teardown cannot fail.
            /// aligned_alloc()/free() is charged to the memory tracker automatically via the
            /// jemalloc interceptors in malloc.cpp; the raw mmap()/munmap() here bypasses them, so
            /// account for the mapping explicitly to keep one alt-signal stack per thread visible
            /// in MemoryTracking and memory sampling.
            auto trace = CurrentMemoryTracker::allocNoThrow(getSize());

            data = ::mmap(nullptr, getSize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (data == MAP_FAILED)
            {
                data = nullptr;
                [[maybe_unused]] auto rollback = CurrentMemoryTracker::free(getSize());
                throw ErrnoException(ErrorCodes::CANNOT_ALLOCATE_MEMORY, "Cannot mmap ThreadStack");
            }
            trace.onAlloc(data, getSize());

            try
            {
                /// Since the stack grows downward, we need to protect the first page
                memoryGuardInstall(data, page_size);
            }
            catch (...)
            {
                ::munmap(data, getSize());
                auto free_trace = CurrentMemoryTracker::free(getSize());
                free_trace.onFree(data, getSize());
                throw;
            }
        }
        else
        {
            data = aligned_alloc(page_size, getSize());
            if (!data)
                throw ErrnoException(ErrorCodes::CANNOT_ALLOCATE_MEMORY, "Cannot allocate ThreadStack");
        }
    }
    ~ThreadStack()
    {
        if constexpr (guardPagesEnabled())
        {
            /// This region is registered as the thread's alternative signal stack (sigaltstack)
            /// in ThreadStatus(). Disable it before unmapping, otherwise SIGSEGV stays SA_ONSTACK
            /// with ss_sp pointing at freed, unmapped memory: a late fault during thread teardown
            /// would then recurse into an invalid alt stack and lose the crash report or fault
            /// again while handling the first fault. If SS_DISABLE fails, keep the mapping (leak
            /// and log) rather than leave an armed alt stack pointing at unmapped memory.
            stack_t disable_altstack{};
            disable_altstack.ss_flags = SS_DISABLE;
            if (0 != sigaltstack(&disable_altstack, nullptr))
            {
                LOG_ERROR(
                    getLogger("ThreadStatus"),
                    "Cannot disable alternative signal stack before unmapping it, leaking the mapping: {}",
                    errnoToString());
                return;
            }

            /// The guarded stack (including its guard page) was mmap()'d as one region; a single
            /// munmap() lifts the guard and frees it at once. munmap() of the whole mapping does
            /// not grow the VMA count, so it cannot fail with ENOMEM the way mprotect() could.
            ::munmap(data, getSize());
            /// Balance the explicit allocNoThrow() in the ctor (raw munmap bypasses the tracker).
            auto trace = CurrentMemoryTracker::free(getSize());
            trace.onFree(data, getSize());
            return;
        }

        free(data);
    }

    static size_t getSize()
    {
        auto size = std::max<size_t>({UNWIND_MINSIGSTKSZ, static_cast<size_t>(MINSIGSTKSZ), static_cast<size_t>(getPageSize())});

        /// aligned_alloc() requires size to be a multiple of alignment, but MINSIGSTKSZ on
        /// glibc >= 2.34 is a runtime sysconf(_SC_SIGSTKSZ) value that may not be page-aligned.
        /// Not the case for official builds: they use the static MINSIGSTKSZ from the bundled sysroot.
        size = ::Memory::alignUp(size, getPageSize());

        if constexpr (guardPagesEnabled())
            size += getPageSize();

        return size;
    }
    void * getData() const { return data; }

private:
    void * data = nullptr;
};

}

static thread_local ThreadStack alt_stack;
static thread_local bool has_alt_stack = false;
#endif


ThreadStatus::ThreadStatus()
    : thread_id(getThreadId())
{
    chassert(!current_thread);

    last_rusage = std::make_unique<RUsageCounters>();

    memory_tracker.setDescription("Thread");
    /// memory_tracker is already parented to total_memory_tracker, so a thread that never attaches
    /// to a group still honors total_memory_tracker_sample_probability.
    resolveMemorySampleConfig();
    log = getLogger("ThreadStatus");

    current_thread = this;

    /// NOTE: It is important not to do any non-trivial actions (like updating ProfileEvents or logging) before ThreadStatus is created
    /// Otherwise it could lead to SIGSEGV due to current_thread dereferencing

    /// Will set alternative signal stack to provide diagnostics for stack overflow errors.
    /// If not already installed for current thread.
    /// Sanitizer makes larger stack usage and also it's incompatible with alternative stack by default (it sets up and relies on its own).
#if !defined(SANITIZER)
    if (!has_alt_stack)
    {
        /// Don't repeat tries even if not installed successfully.
        has_alt_stack = true;

        /// We have to call 'sigaltstack' before first 'sigaction'. (It does not work other way, for unknown reason).
        stack_t altstack_description{};
        altstack_description.ss_sp = alt_stack.getData();
        altstack_description.ss_flags = 0;
        altstack_description.ss_size = ThreadStack::getSize();

        if (0 != sigaltstack(&altstack_description, nullptr))
        {
            LOG_WARNING(log, "Cannot set alternative signal stack for thread, {}", errnoToString());
        }
        else
        {
            /// Obtain existing sigaction and modify it by adding a flag.
            struct sigaction action{};
            if (0 != sigaction(SIGSEGV, nullptr, &action))
            {
                LOG_WARNING(log, "Cannot obtain previous signal action to set alternative signal stack for thread, {}", errnoToString());
            }
            else if (!(action.sa_flags & SA_ONSTACK))
            {
                action.sa_flags |= SA_ONSTACK;

                if (0 != sigaction(SIGSEGV, &action, nullptr))
                {
                    LOG_WARNING(log, "Cannot set action with alternative signal stack for thread, {}", errnoToString());
                }
            }
        }
    }
#endif
}

ThreadGroupPtr ThreadStatus::getThreadGroup() const
{
    chassert(current_thread == this);
    return thread_group;
}

void ThreadStatus::setQueryId(std::string && new_query_id) noexcept
{
    chassert(query_id.empty());
    SignalUnsafeMutationGuard guard(is_query_id_usable);
    query_id = std::move(new_query_id);
}

void ThreadStatus::clearQueryId() noexcept
{
    SignalUnsafeMutationGuard guard(is_query_id_usable);
    query_id.clear();
}

std::string_view ThreadStatus::getQueryId() const
{
    if (!is_query_id_usable.load(std::memory_order_acquire))
        return "";

    std::atomic_signal_fence(std::memory_order_seq_cst);
    return query_id;
}

ContextPtr ThreadStatus::tryGetQueryContext() const
{
    return query_context.lock();
}

ContextPtr ThreadStatus::getGlobalContext() const
{
    return global_context.lock();
}

void ThreadGroup::attachInternalTextLogsQueue(const InternalTextLogsQueuePtr & logs_queue, LogsLevel logs_level)
{
    std::lock_guard lock(mutex);
    shared_data.logs_queue_ptr = logs_queue;
    shared_data.client_logs_level = logs_level;
}

void ThreadStatus::attachInternalTextLogsQueue(const InternalTextLogsQueuePtr & logs_queue,
                                               LogsLevel logs_level)
{
    local_data.logs_queue_ptr = logs_queue;
    local_data.client_logs_level = logs_level;

    if (thread_group)
        thread_group->attachInternalTextLogsQueue(logs_queue, logs_level);
}

InternalTextLogsQueuePtr ThreadStatus::getInternalTextLogsQueue() const
{
    return local_data.logs_queue_ptr.lock();
}

InternalProfileEventsQueuePtr ThreadStatus::getInternalProfileEventsQueue() const
{
    return local_data.profile_queue_ptr.lock();
}

const String & ThreadStatus::getQueryForLog() const
{
    return local_data.query_for_logs;
}

LogsLevel ThreadStatus::getClientLogsLevel() const
{
    return local_data.client_logs_level;
}

void ThreadStatus::flushUntrackedMemory()
{
    /// The deferred bytes our contribution accounted for are about to be tracked, so remove it.
    per_cpu_memory.release(per_cpu_untracked_memory);

    if (untracked_memory == 0)
        return;

    MemoryTrackerBlockerInThread blocker(untracked_memory_blocker_level);
    Int64 current_untracked_memory = untracked_memory;
    untracked_memory = 0;
    memory_tracker.adjustWithUntrackedMemory(current_untracked_memory);
}

bool ThreadStatus::isQueryCanceled() const
{
    if (!thread_group)
        return false;

    if (local_data.query_is_canceled_predicate)
        return local_data.query_is_canceled_predicate();
    return false;
}

void ThreadStatus::throwIfQueryCanceled() const
{
    if (!thread_group)
        return;

    if (local_data.throw_if_query_canceled_predicate)
        local_data.throw_if_query_canceled_predicate();
}

size_t ThreadStatus::getNextPlanStepIndex() const
{
    return local_data.plan_step_index->fetch_add(1);
}

size_t ThreadStatus::getNextPipelineProcessorIndex() const
{
    return local_data.pipeline_processor_index->fetch_add(1);
}

ThreadStatus::~ThreadStatus()
{
    /// It may cause segfault if query_context was destroyed, but was not detached
    auto query_context_ptr = query_context.lock();
    chassert((!query_context_ptr && getQueryId().empty()) || (query_context_ptr && getQueryId() == query_context_ptr->getCurrentQueryId()));

    /// detachGroup if it was attached
    if (deleter)
        deleter();

    chassert(current_thread == this);

    /// Flush untracked_memory **right before** switching the current_thread to avoid losing untracked_memory in deleter (detachFromGroup)
    flushUntrackedMemory();

    /// Only change current_thread if it's currently being used by this ThreadStatus
    /// For example, PushingToViews chain creates and deletes ThreadStatus instances while running in the main query thread
    if (current_thread == this)
        current_thread = nullptr;
    else
        LOG_FATAL(log, "current_thread contains invalid address");
}

void ThreadStatus::updatePerformanceCounters()
{
    try
    {
        auto & counters = current_performance_counters ? *current_performance_counters : performance_counters;
        RUsageCounters::updateProfileEvents(*last_rusage, counters);
        if (taskstats)
            taskstats->updateCounters(counters);
    }
    catch (...)
    {
        tryLogCurrentException(log);
    }
}

void ThreadStatus::updatePerformanceCountersIfNeeded()
{
    if (last_rusage->thread_id == 0)
        return; // Performance counters are not initialized, so there is no need to update them

    constexpr UInt64 performance_counters_update_period_microseconds = 10 * 1000; // 10 milliseconds
    UInt64 total_elapsed_microseconds = stopwatch.elapsedMicroseconds();
    if (last_performance_counters_update_time + performance_counters_update_period_microseconds < total_elapsed_microseconds)
    {
        updatePerformanceCounters();
        last_performance_counters_update_time = total_elapsed_microseconds;
    }
}

void ThreadStatus::onFatalError()
{
    if (fatal_error_callback)
        fatal_error_callback();
}

ThreadStatus * MainThreadStatus::main_thread = nullptr;
std::atomic_flag MainThreadStatus::is_initialized;

MainThreadStatus & MainThreadStatus::getInstance()
{
    static MainThreadStatus thread_status;
    return thread_status;
}

MainThreadStatus::MainThreadStatus()
{
    main_thread = current_thread;
    is_initialized.test_and_set(std::memory_order_relaxed);
}

MainThreadStatus::~MainThreadStatus()
{
    reset();
    /// Stop gathering task stats. We do this to avoid issues due to static object destruction order
    /// `MainThreadStatus thread_status` inside MainThreadStatus::getInstance might call detachFromGroup which calls taskstats->updateCounters
    /// `thread_local auto metrics_provider` inside TasksStatsCounters::TasksStatsCounters holds the file descriptors open
    /// If the `metrics_provider` static object is destroyed first then by the time when the destructor of `thread_status` is called
    /// the file descriptors are closed, which will throw errors.
    /// As we don't really care about stats of the main thread (they won't be used) it's simpler to just disable them before the
    /// implicit ~ThreadStatus is called here
    getInstance().taskstats = nullptr;
    main_thread = nullptr;
}

}
