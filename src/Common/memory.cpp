#include <sys/mman.h>
#include <cerrno>
#include <Poco/Environment.h>
#include <base/errnoToString.h>
#include <Common/Exception.h>
#include <Common/ErrnoException.h>
#include <Common/Logger.h>
#include <Common/VersionNumber.h>
#include <Common/logger_useful.h>
#include <Common/memory.h>

#ifdef OS_LINUX
#if !defined(MADV_GUARD_INSTALL)
#define MADV_GUARD_INSTALL 102
#endif

#if !defined(MADV_GUARD_REMOVE)
#define MADV_GUARD_REMOVE 103
#endif

static bool supportsGuardPages()
{
    DB::VersionNumber madv_guard_minimal_version(6, 13, 0);
    DB::VersionNumber linux_version(Poco::Environment::osVersion());
    return (linux_version >= madv_guard_minimal_version);
}
static bool supports_guard_pages = supportsGuardPages();
#endif // OS_LINUX

namespace DB::ErrorCodes
{
    extern const int SYSTEM_ERROR;
}

/// Uses MADV_GUARD_INSTALL if available, or mprotect() if not
void memoryGuardInstall(void *addr, size_t len)
{
#ifdef OS_LINUX
    if (supports_guard_pages)
    {
        if (madvise(addr, len, MADV_GUARD_INSTALL))
            throw DB::ErrnoException(DB::ErrorCodes::SYSTEM_ERROR, "Cannot madvise(MADV_GUARD_INSTALL)");
    }
    else
#endif
    {
        if (mprotect(addr, len, PROT_NONE))
            throw DB::ErrnoException(DB::ErrorCodes::SYSTEM_ERROR, "Cannot mprotect(PROT_NONE)");
    }
}

/// Uses MADV_GUARD_REMOVE if available, or mprotect() if not
void memoryGuardRemove(void *addr, size_t len)
{
#ifdef OS_LINUX
    if (supports_guard_pages)
    {
        if (madvise(addr, len, MADV_GUARD_REMOVE))
            throw DB::ErrnoException(DB::ErrorCodes::SYSTEM_ERROR, "Cannot madvise(MADV_GUARD_REMOVE)");
    }
    else
#endif
    {
        if (mprotect(addr, len, PROT_READ|PROT_WRITE))
            throw DB::ErrnoException(DB::ErrorCodes::SYSTEM_ERROR, "Cannot mprotect(PROT_READ|PROT_WRITE)");
    }
}

bool memoryGuardRemoveNoThrow(void *addr, size_t len) noexcept
{
    const char * syscall_name = nullptr;
    int ret = 0;
#ifdef OS_LINUX
    if (supports_guard_pages)
    {
        syscall_name = "madvise(MADV_GUARD_REMOVE)";
        ret = madvise(addr, len, MADV_GUARD_REMOVE);
    }
    else
#endif
    {
        syscall_name = "mprotect(PROT_READ|PROT_WRITE)";
        ret = mprotect(addr, len, PROT_READ|PROT_WRITE);
    }

    if (ret == 0)
        return true;

    /// Callers run on no-throw teardown paths and leak the stack rather than terminate, so this
    /// log is the only trace tying later address-space growth back to the failing syscall.
    /// LOG_ERROR may allocate, so any throw is swallowed to preserve the no-throw contract.
    const int saved_errno = errno;
    try
    {
        LOG_ERROR(
            getLogger("MemoryGuard"),
            "Cannot remove guard page via {} at {} (len {}): {}. Stack will be leaked.",
            syscall_name, addr, len, errnoToString(saved_errno));
    }
    catch (...) // NOLINT(bugprone-empty-catch)
    {
        /// Ok: the failure was already logged above; swallow to preserve the noexcept contract.
    }
    return false;
}
