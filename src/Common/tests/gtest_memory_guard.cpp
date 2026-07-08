#include <gtest/gtest.h>

#include <sys/mman.h>
#include <base/getPageSize.h>
#include <Common/memory.h>

/// FiberStack::deallocate() and ~ThreadStack() run on boost's noexcept fiber-teardown path and
/// on a destructor. Guarded stacks are mmap()'d as one region and torn down with a single
/// munmap(), so teardown does not touch the VMA count and cannot fail with the ENOMEM that
/// mprotect()-restore hit under vm.max_map_count pressure (STID 3392-5951, hedged-connections /
/// distributed_index_analysis). This exercises the same install-then-munmap lifecycle.

/// The guard page can be installed on an mmap()'d region and the whole region freed by a single
/// munmap(), matching FiberStack/ThreadStack: no separate guard-remove syscall is needed.
TEST(MemoryGuard, InstallThenMunmapWholeRegion)
{
    const size_t page_size = getPageSize();
    const size_t num_bytes = 2 * page_size; /// guard page + one usable page

    void * data = ::mmap(nullptr, num_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(data, MAP_FAILED);

    EXPECT_NO_THROW(memoryGuardInstall(data, page_size));

    /// Teardown on the real paths is exactly this single call; it must not fail.
    EXPECT_EQ(::munmap(data, num_bytes), 0);
}

/// memoryGuardRemove() still exists (used only on non-teardown paths) and still throws on a
/// failing syscall; verify it round-trips on a properly guarded page.
TEST(MemoryGuard, InstallAndRemoveRoundTrip)
{
    const size_t page_size = getPageSize();
    void * data = ::mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(data, MAP_FAILED);

    EXPECT_NO_THROW(memoryGuardInstall(data, page_size));
    EXPECT_NO_THROW(memoryGuardRemove(data, page_size));

    EXPECT_EQ(::munmap(data, page_size), 0);
}
