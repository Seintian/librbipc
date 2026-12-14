/**
 * @file rbipc_vmem.c
 * @brief Implementation of virtual memory management, linear data mapping, and
 * circular ring mirror.
 * @details Implements kernel virtual memory mappings using POSIX @c mmap and @c
 * munmap. Provides single 1x linear mappings for discrete slot queues as well
 * as anonymous memory reservation and consecutive @c MAP_FIXED bindings for
 * byte-stream mirrors.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_vmem.h"
#include "rbipc_attr.h"
#include "rbipc_math.h"
#include "rbipc_predicate.h"

#include <errno.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/**
 * @brief Maps a shared, read-write region of the given size at a file offset.
 * @details Invokes @c mmap with @c MAP_SHARED and @c PROT_READ | @c PROT_WRITE,
 *          then requests huge pages when the region is large enough.
 */
RBIPC_INLINE int rbipc_vmem_map_shared(int fd, size_t offset, size_t size,
                                       void **RBIPC_RESTRICT out_map) {
    void *map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                     (off_t)offset);
    if (map == MAP_FAILED) {
        return RBIPC_ERR_SYS;
    }
#ifdef MADV_HUGEPAGE
    if (size >= rbipc_huge_page_size()) {
        (void)madvise(map, size, MADV_HUGEPAGE);
    }
#endif
    *out_map = map;
    return RBIPC_OK;
}

/**
 * @brief Maps the control header and slot descriptor metadata region.
 * @details Invokes @c mmap with flags @c MAP_SHARED and protections @c
 * PROT_READ | @c PROT_WRITE.
 */
int rbipc_vmem_map_ctrl(int fd, size_t size, void **RBIPC_RESTRICT out_map) {
    if (RBIPC_UNLIKELY(!rbipc_is_valid_fd(fd) || size == 0 || !out_map)) {
        return RBIPC_ERR_INVAL;
    }
    return rbipc_vmem_map_shared(fd, 0, size, out_map);
}

/**
 * @brief Unmaps a region, tolerating a permanent mseal(2) seal.
 * @details munmap() is blocked on sealed regions; the failure is intentionally
 *          ignored because the address range stays reserved for the process
 *          lifetime (documented behavior for sealed isolated rings).
 */
RBIPC_LEAF
void rbipc_vmem_unmap_tolerate_sealed(void *map, size_t size) {
    if (map && size > 0) {
        if (RBIPC_UNLIKELY(munmap(map, size) != 0 &&
                           (errno == EPERM || errno == EINVAL))) {
            /* Region was permanently sealed via mseal(2): munmap() is blocked.
             */
        }
    }
}

/**
 * @brief Unmaps the control header and slot metadata virtual memory region.
 * @details Invokes @c munmap on the previously allocated control address range.
 */
RBIPC_LEAF
void rbipc_vmem_unmap_ctrl(void *map, size_t size) {
    rbipc_vmem_unmap_tolerate_sealed(map, size);
}

/**
 * @brief Maps the single 1x data buffer region into virtual memory.
 */
int rbipc_vmem_map_data(int fd, size_t offset, size_t data_size,
                        void **RBIPC_RESTRICT out_data_map) {
    if (RBIPC_UNLIKELY(!rbipc_is_valid_fd(fd) || data_size == 0 ||
                       !out_data_map)) {
        return RBIPC_ERR_INVAL;
    }
    size_t double_size = 0;
    if (RBIPC_UNLIKELY(RBIPC_CKD_MUL(&double_size, data_size, (size_t)2U))) {
        return RBIPC_ERR_OVERFLOW;
    }
    return rbipc_vmem_map_shared(fd, offset, data_size, out_data_map);
}

/**
 * @brief Unmaps the single 1x data buffer region.
 */
RBIPC_LEAF
void rbipc_vmem_unmap_data(void *data_map, size_t data_size) {
    rbipc_vmem_unmap_tolerate_sealed(data_map, data_size);
}

/**
 * @brief Reserves a contiguous span of uncommitted virtual address space.
 * @details Obtains a reservation of @p total_size bytes with @c PROT_NONE
 *          and @c MAP_PRIVATE | @c MAP_ANONYMOUS to guarantee that no other
 * allocation can be placed in the target virtual address range.
 *
 * @param[in]  total_size Size in bytes of the address space span to reserve (2
 * * data_size).
 * @param[in]  align      Required base address alignment in bytes.
 * @param[out] out_anon   Pointer to receive the allocated base address.
 *
 * @return Status code indicating the result of the virtual address reservation.
 * @retval RBIPC_OK        Address space reservation succeeded.
 * @retval RBIPC_ERR_NOMEM Kernel failed to allocate virtual address space.
 */
RBIPC_INLINE int rbipc_vmem_reserve_address_space(
    size_t total_size, size_t align, void **RBIPC_RESTRICT out_anon) {
    if (align <= rbipc_page_size()) {
        void *anon = mmap(nullptr, total_size, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (anon == MAP_FAILED) {
            return RBIPC_ERR_NOMEM;
        }
        *out_anon = anon;
        return RBIPC_OK;
    }

    size_t reserve_size = 0;
    if (RBIPC_UNLIKELY(RBIPC_CKD_ADD(&reserve_size, total_size, align))) {
        return RBIPC_ERR_OVERFLOW;
    }
    void *raw = mmap(nullptr, reserve_size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return RBIPC_ERR_NOMEM;
    }
    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t aligned_addr = (raw_addr + (align - 1U)) & ~(align - 1U);
    size_t prefix = (size_t)(aligned_addr - raw_addr);
    size_t suffix = reserve_size - prefix - total_size;
    char *aligned = (char *)raw + prefix;
    if (prefix > 0) {
        munmap(raw, prefix);
    }
    if (suffix > 0) {
        munmap(aligned + total_size, suffix);
    }
    *out_anon = aligned;
    return RBIPC_OK;
}

/**
 * @brief Binds both halves of the reserved virtual address span to the shared
 * memory data region.
 * @details Overwrites the reserved address space with two consecutive shared
 * mappings utilizing @c MAP_FIXED. Both mappings reference the exact same file
 * descriptor and file byte offset.
 *
 * @param[in] fd        Shared memory file descriptor.
 * @param[in] offset    Byte offset within the shared memory file where the data
 * buffer begins.
 * @param[in] data_size Size in bytes of a single data buffer.
 * @param[in] anon      Base virtual address of the reserved address space span.
 *
 * @return Status code indicating the result of the binding operation.
 * @retval RBIPC_OK      Both mirror halves successfully bound to the shared
 * memory backing store.
 * @retval RBIPC_ERR_SYS Kernel @c mmap failed for either half.
 */
RBIPC_INLINE int rbipc_vmem_bind_mirror_halves(int fd, size_t offset,
                                               size_t data_size, void *anon) {
    /* Map first circular buffer half */
    void *m1 = mmap(anon, data_size, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED, fd, (off_t)offset);
    if (m1 == MAP_FAILED) {
        return RBIPC_ERR_SYS;
    }

    /* Map second circular buffer half to the exact same shared memory offset */
    void *m2 = mmap((char *)anon + data_size, data_size, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED, fd, (off_t)offset);
    if (m2 == MAP_FAILED) {
        return RBIPC_ERR_SYS;
    }

#ifdef MADV_HUGEPAGE
    if (data_size >= rbipc_huge_page_size()) {
        (void)madvise(m1, data_size, MADV_HUGEPAGE);
        (void)madvise(m2, data_size, MADV_HUGEPAGE);
    }
#endif

    return RBIPC_OK;
}

/**
 * @brief Constructs a double-mapped contiguous virtual address mirror for the
 * circular data buffer.
 * @details Atomically orchestrates the reservation of (2 * data_size) virtual
 * address space followed by consecutive @c MAP_FIXED bindings of both mirror
 * halves.
 */
int rbipc_vmem_map_double(int fd, size_t offset, size_t data_size,
                          void **RBIPC_RESTRICT out_data_map) {
    if (RBIPC_UNLIKELY(!rbipc_is_valid_fd(fd) || data_size == 0 ||
                       !out_data_map)) {
        return RBIPC_ERR_INVAL;
    }
    size_t total_size = 0;
    if (RBIPC_UNLIKELY(RBIPC_CKD_MUL(&total_size, data_size, (size_t)2U))) {
        return RBIPC_ERR_OVERFLOW;
    }

    void *anon = nullptr;
    size_t hps = rbipc_huge_page_size();
    size_t align = (data_size >= hps) ? hps : rbipc_page_size();
    int rc = rbipc_vmem_reserve_address_space(total_size, align, &anon);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    rc = rbipc_vmem_bind_mirror_halves(fd, offset, data_size, anon);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        munmap(anon, total_size);
        return rc;
    }

    *out_data_map = anon;
    return RBIPC_OK;
}

/**
 * @brief Unmaps the double-mapped virtual buffer mirror.
 * @details Unmaps the entire contiguous (2 * data_size) virtual address range.
 */
RBIPC_LEAF
void rbipc_vmem_unmap_double(void *data_map, size_t data_size) {
    size_t total_size = 0;
    if (data_map && data_size > 0 &&
        !RBIPC_CKD_MUL(&total_size, data_size, (size_t)2U)) {
        rbipc_vmem_unmap_tolerate_sealed(data_map, total_size);
    }
}

/**
 * @brief Checks whether the host Linux kernel supports mseal(2) (Linux 6.10+).
 * @details Cached capability probe. _Atomic since rbipc_mseal_available() may
 * be invoked concurrently by multiple threads; the idempotent write (1 or 0)
 *          converges so relaxed ordering is sufficient.
 */
bool rbipc_mseal_available(void) {
#ifdef SYS_mseal
    static RBIPC_ATOMIC(int) cached_supported = -1;
    const int cd =
        atomic_load_explicit(&cached_supported, memory_order_relaxed);
    if (cd != -1) {
        return cd == 1;
    }
    long ret = syscall(SYS_mseal, 0, 0, 0);
    const int supported = (ret == 0 || (ret == -1 && errno == EINVAL)) ? 1 : 0;
    atomic_store_explicit(&cached_supported, supported, memory_order_relaxed);
    return supported == 1;
#else
    return false;
#endif
}

/**
 * @brief Permanently seals a virtual memory area against permission changes,
 * unmapping, or remapping using Linux 6.10+ mseal(2).
 */
int rbipc_vmem_seal(void *addr, size_t len) {
    if (RBIPC_UNLIKELY(!addr || len == 0)) {
        return RBIPC_ERR_INVAL;
    }
#ifdef SYS_mseal
    if (!rbipc_mseal_available()) {
        return RBIPC_ERR_NOTSUP;
    }
    long ret = syscall(SYS_mseal, addr, len, 0);
    if (ret != 0) {
        return (errno == ENOSYS) ? RBIPC_ERR_NOTSUP : RBIPC_ERR_SYS;
    }
    return RBIPC_OK;
#else
    return RBIPC_ERR_NOTSUP;
#endif
}
