#include <gtest/gtest.h>

#include <cstdlib>
#include <base/getPageSize.h>
#include <Common/memory.h>

/// memoryGuardRemoveNoThrow is used on no-throw teardown paths (FiberStack::deallocate,
/// ~ThreadStack). A throw there escapes the boost fiber / destructor noexcept boundary and
/// aborts the server with std::terminate (STID 3392-5951: mprotect ENOMEM under VMA pressure
/// on the hedged-connections / distributed_index_analysis path). It must never throw and must
/// report success/failure via its return value.

TEST(MemoryGuard, RemoveNoThrowSucceedsOnGuardedPage)
{
    const size_t page_size = getPageSize();
    void * data = ::aligned_alloc(page_size, page_size);
    ASSERT_NE(data, nullptr);

    memoryGuardInstall(data, page_size);
    EXPECT_TRUE(memoryGuardRemoveNoThrow(data, page_size));

    ::free(data);
}

TEST(MemoryGuard, RemoveOnBogusAddressThrowsButNoThrowVariantDoesNot)
{
    /// A page-aligned but unmapped address makes the guard-remove syscall fail. This is the
    /// same failure shape as the ENOMEM seen in CI. Both directions:
    ///   - the throwing variant propagates (pre-fix this escaped ~Fiber's noexcept -> terminate)
    ///   - the no-throw variant reports failure via its return value and never propagates
    void * bogus = reinterpret_cast<void *>(static_cast<uintptr_t>(getPageSize()));
    const size_t page_size = getPageSize();

    EXPECT_ANY_THROW(memoryGuardRemove(bogus, page_size));

    bool removed = true;
    EXPECT_NO_THROW({ removed = memoryGuardRemoveNoThrow(bogus, page_size); });
    EXPECT_FALSE(removed);
}
