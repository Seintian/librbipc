/**
 * @file rbipc_shm.h
 * @brief Shared memory file descriptor lifecycle, layout geometry, and kernel
 * file sealing.
 *
 * @details Implements geometric calculations for shared memory offsets, file
 * creation via POSIX shm_open or Linux memfd_create, and sealing via fcntl
 * F_ADD_SEALS to prevent SIGBUS panics.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_SHM_H
#define RBIPC_SHM_H

#include "rbipc.h"
#include "rbipc_attr.h"

#include <stddef.h>
#include <stdint.h>

/**
 * @def RBIPC_SHM_PERM_MASK
 * @brief Mask of the portable permission and special mode bits in a mode_t
 * value.
 */
#define RBIPC_SHM_PERM_MASK                                                    \
    (S_ISUID | S_ISGID | S_ISVTX | S_IRWXU | S_IRWXG | S_IRWXO)

/**
 * @struct rbipc_layout_t
 * @brief Precomputed geometric memory layout offsets and partition boundaries.
 */
typedef struct {
    uint32_t capacity; /**< Validated slot count (strictly a power of two). */
    uint32_t aligned_slot_size; /**< Payload capacity per slot aligned to
                                   cache-line boundary (64 bytes). */
    size_t data_offset; /**< Page-aligned byte offset within file where payload
                           data begins. */
    size_t data_size; /**< Page-aligned byte size of the single circular payload
                         buffer. */
    size_t
        total_shm_size; /**< Total shared memory file allocation size (metadata
                           + data). */
} rbipc_layout_t;

/**
 * @brief Calculate shared memory geometric partitions with integer overflow
 * checks.
 *
 * @details Validates capacity (power of two), aligns slot size to 64 bytes,
 * computes metadata size (header + slots), and aligns data offset and data size
 * to system page size.
 *
 * @param[in]  capacity  Requested slot count.
 * @param[in]  slot_size Requested payload byte capacity per slot.
 * @param[in]  page_size Host virtual memory page size in bytes.
 * @param[out] layout    Precomputed layout geometry descriptor to populate.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if capacity is invalid, slot_size is zero, or
 * page_size is invalid.
 * @retval RBIPC_ERR_OVERFLOW if arithmetic multiplication overflows size_t.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_shm_calc_layout(
    uint32_t capacity, uint32_t slot_size, size_t page_size,
    rbipc_layout_t *RBIPC_RESTRICT layout);

/**
 * @brief Extended layout calculator taking operational mode flags into account.
 *
 * @param[in]  capacity  Requested slot capacity (must be power of two).
 * @param[in]  slot_size Requested payload byte capacity per slot.
 * @param[in]  page_size Host virtual memory page size in bytes.
 * @param[in]  flags     Operational mode flags (e.g. @ref
 * RBIPC_FLAG_WAIT_FREE).
 * @param[out] layout    Precomputed layout geometry descriptor to populate.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if capacity is invalid, slot_size is zero, or
 * page_size is invalid.
 * @retval RBIPC_ERR_OVERFLOW if arithmetic multiplication overflows size_t.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_shm_calc_layout_ex(
    uint32_t capacity, uint32_t slot_size, size_t page_size, uint32_t flags,
    rbipc_layout_t *RBIPC_RESTRICT layout);

/**
 * @brief Create and truncate a new shared memory file descriptor.
 *
 * @details If @p name is non-null, creates a named POSIX shared memory object
 * via `shm_open(O_CREAT | O_EXCL)`. If @p name is NULL, creates an anonymous
 * Linux memory file descriptor via `memfd_create()`. Truncates the opened file
 * descriptor to @p total_size via `ftruncate()`.
 *
 * @param[in]  name       POSIX shared memory name, or NULL for anonymous memfd.
 * @param[in]  total_size Allocation byte size to truncate file to.
 * @param[in]  flags      Creation behavior flags (e.g. @ref RBIPC_CREATE_EXCL
 * or @ref RBIPC_CREATE_OVERWRITE).
 * @param[in]  mode       POSIX file permission mode bits (or 0 for the default
 * @c 0660, rw-rw----).
 * @param[out] out_fd     Location to store the opened file descriptor.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p out_fd is NULL or @p total_size is zero.
 * @retval RBIPC_ERR_SYS   if shm_open, memfd_create, or ftruncate fails.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_shm_create_ex(
    const char *RBIPC_RESTRICT name, size_t total_size, uint32_t flags,
    mode_t mode, int *RBIPC_RESTRICT out_fd);

/**
 * @brief Create a new shared memory file descriptor with default exclusive
 * flags and zero mode.
 *
 * @param[in]  name       POSIX shared memory name, or NULL for anonymous memfd.
 * @param[in]  total_size Allocation byte size to truncate file to.
 * @param[out] out_fd     Location to store the opened file descriptor.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p out_fd is NULL or @p total_size is zero.
 * @retval RBIPC_ERR_SYS   if shm_open, memfd_create, or ftruncate fails.
 *
 * @see rbipc_shm_create_ex
 */
RBIPC_INLINE int rbipc_shm_create(const char *RBIPC_RESTRICT name,
                                  size_t total_size,
                                  int *RBIPC_RESTRICT out_fd) {
    return rbipc_shm_create_ex(name, total_size, RBIPC_CREATE_EXCL, 0, out_fd);
}

/**
 * @brief Open an existing named POSIX shared memory file descriptor.
 *
 * @param[in]  name   POSIX shared memory name.
 * @param[out] out_fd Location to store the opened file descriptor.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p name or @p out_fd is NULL.
 * @retval RBIPC_ERR_SYS   if shm_open fails.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_shm_open(
    const char *RBIPC_RESTRICT name, int *RBIPC_RESTRICT out_fd);

/**
 * @brief Apply Linux file seals to prevent file resizing or truncation.
 *
 * @details Applies `F_SEAL_SHRINK | F_SEAL_GROW` via `fcntl(F_ADD_SEALS)` to
 * protect mapped memory against truncation SIGBUS signals.
 *
 * @param[in] fd Shared memory file descriptor.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL  if @p fd is invalid.
 * @retval RBIPC_ERR_NOTSUP if file sealing is unsupported by the kernel/fs.
 * @retval RBIPC_ERR_SYS    if sealing fails unexpectedly.
 */
RBIPC_INTERNAL RBIPC_LEAF int rbipc_shm_seal(int fd);

/**
 * @brief Unlink a named POSIX shared memory object.
 *
 * @param[in] name POSIX shared memory name.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p name is NULL.
 * @retval RBIPC_ERR_SYS   if shm_unlink fails.
 */
RBIPC_INTERNAL RBIPC_LEAF int rbipc_shm_unlink(const char *name);

/**
 * @brief Close an open file descriptor defensively.
 *
 * @param[in] fd File descriptor to close.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_shm_close(int fd);

#endif /* RBIPC_SHM_H */
