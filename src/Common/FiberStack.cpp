#include <base/defines.h>
#include <base/MemorySanitizer.h>
#include <Common/formatReadable.h>
#include <Common/CurrentMemoryTracker.h>
#include <Common/Exception.h>
#include <Common/ErrnoException.h>
#include <Common/memory.h>
#include <base/getPageSize.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <Common/FiberStack.h>

#if defined(BOOST_USE_VALGRIND)
#include <valgrind/valgrind.h>
#endif

/// Required for older Darwin builds, that lack definition of MAP_ANONYMOUS
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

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
}

namespace DB::ErrorCodes
{
    extern const int CANNOT_ALLOCATE_MEMORY;
}


FiberStack::FiberStack(size_t stack_size_)
    : stack_size(stack_size_)
    , page_size(getPageSize())
{
}

boost::context::stack_context FiberStack::allocate() const
{
    size_t num_pages = 1 + (stack_size - 1) / page_size;

    if constexpr (guardPagesEnabled())
        /// Add one page at bottom that will be used as guard-page
        num_pages += 1;

    size_t num_bytes = num_pages * page_size;

    void * data = nullptr;
    if constexpr (guardPagesEnabled())
    {
        /// Map the guarded stack as its own anonymous region (as boost's
        /// protected_fixedsize_stack does) rather than aligned_alloc()+mprotect() on the shared
        /// malloc arena. An mprotect(PROT_NONE) guard splits the arena's VMA, and restoring the
        /// page at teardown can fail with ENOMEM once vm.max_map_count is reached. munmap() of
        /// the whole region at deallocate() never grows the VMA count, so teardown is inherently
        /// no-throw and cannot leave a stale PROT_NONE hole behind.
        /// aligned_alloc()/free() is charged to the memory tracker automatically via the jemalloc
        /// interceptors in malloc.cpp; the raw mmap()/munmap() here bypasses them, so account for
        /// the mapping explicitly to keep one guarded fiber stack per fiber visible in
        /// MemoryTracking and memory sampling.
        auto trace = CurrentMemoryTracker::allocNoThrow(num_bytes);

        data = ::mmap(nullptr, num_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (data == MAP_FAILED)
        {
            [[maybe_unused]] auto rollback = CurrentMemoryTracker::free(num_bytes);
            throw DB::ErrnoException(DB::ErrorCodes::CANNOT_ALLOCATE_MEMORY, "Cannot mmap FiberStack");
        }
        trace.onAlloc(data, num_bytes);

        /// TODO: make reports on illegal guard page access more clear.
        /// Currently we will see segfault and almost random stacktrace.
        try
        {
            memoryGuardInstall(data, page_size);
        }
        catch (...)
        {
            ::munmap(data, num_bytes);
            auto free_trace = CurrentMemoryTracker::free(num_bytes);
            free_trace.onFree(data, num_bytes);
            throw;
        }
    }
    else
    {
        data = ::aligned_alloc(page_size, num_bytes);
        if (!data)
            throw DB::ErrnoException(DB::ErrorCodes::CANNOT_ALLOCATE_MEMORY, "Cannot allocate FiberStack");
    }

    boost::context::stack_context sctx;
    sctx.size = num_bytes;
    sctx.sp = static_cast< char * >(data) + sctx.size;
#if defined(BOOST_USE_VALGRIND)
    sctx.valgrind_stack_id = VALGRIND_STACK_REGISTER(sctx.sp, data);
#endif
    return sctx;
}

void FiberStack::deallocate(boost::context::stack_context & sctx) const
{
#if defined(BOOST_USE_VALGRIND)
    VALGRIND_STACK_DEREGISTER(sctx.valgrind_stack_id);
#endif
    void * data = static_cast< char * >(sctx.sp) - sctx.size;

    if constexpr (guardPagesEnabled())
    {
        /// The guarded stack (including its guard page) was mmap()'d as one region, so a single
        /// munmap() lifts the guard and frees the stack at once. This runs on boost's noexcept
        /// fiber-teardown path; unlike mprotect(), munmap() of the whole mapping does not grow
        /// the VMA count and so cannot fail with ENOMEM under vm.max_map_count pressure.
        ::munmap(data, sctx.size);
        /// Balance the explicit allocNoThrow() in allocate() (raw munmap bypasses the tracker).
        auto trace = CurrentMemoryTracker::free(sctx.size);
        trace.onFree(data, sctx.size);
        return;
    }

    ::free(data);
}
