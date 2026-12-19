/**
 * @file rbipc_ring.h
 * @brief Internal ring buffer lifecycle prototypes and helper interfaces.
 * @details This header declares procedures for initializing runtime handles,
 *          probing shared memory layouts during client attachment, and
 * releasing associated virtual memory regions.
 */

#ifndef RBIPC_RING_H
#define RBIPC_RING_H

#include "rbipc.h"
#include "rbipc_internal.h"
#include "rbipc_shm.h"

#include <stddef.h>

/**
 * @brief Initialize and format an open shared memory descriptor into a
 * functional ring buffer.
 *
 * @param[in]  fd         Open writable file descriptor (memfd, shm, or CXL DAX
 * partition).
 * @param[in]  name       Optional object identifier or path.
 * @param[in]  capacity   Slot count (power-of-two).
 * @param[in]  slot_size  Payload capacity per slot.
 * @param[in]  flags      Creation mode flags (e.g. RBIPC_FLAG_CXL,
 * RBIPC_FLAG_WAIT_FREE).
 * @param[in]  roles      Attached roles.
 * @param[in]  page_size  Effective memory page size.
 * @param[out] out_ring   Pointer to receive initialized ring handle.
 * @return @ref RBIPC_OK on success, error code otherwise.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_ring_init_and_format_fd(
    int fd, const char *name, size_t capacity, uint32_t slot_size,
    uint32_t flags, uint32_t roles, size_t page_size, rbipc_ring_t **out_ring);

/**
 * @brief Allocates and initializes a heap-allocated ring buffer runtime handle.
 * @details Allocates a @c struct @c rbipc_ring instance via @c posix_memalign,
 * records all memory mappings and offsets, populates descriptor metadata, and
 * caches the current process PID.
 *
 * @param[in] fd            Shared memory file descriptor.
 * @param[in] name          Optional POSIX shared memory object name (may be @c
 * NULL for anonymous descriptors).
 * @param[in] hdr           Pointer to the mapped control header in virtual
 * memory.
 * @param[in] slots         Pointer to the array of mapped slot descriptors in
 * virtual memory.
 * @param[in] ctrl_map      Base virtual address of the mapped control region.
 * @param[in] ctrl_map_size Size in bytes of the mapped control region.
 * @param[in] data_map      Base virtual address of the shared data mapping (1x
 * linear for slot queues).
 * @param[in] data_size     Size in bytes of a single circular data buffer.
 * @param[in] roles         Bitmask of active participant role flags (@ref
 * RBIPC_ROLE_PRODUCER).
 * @param[in]  is_creator    @c true if this process initialized the shared
 * memory region; @c false otherwise.
 * @param[out] out_ring      Pointer to receive the allocated ring handle.
 *
 * @return @ref RBIPC_OK on success, or an error code on allocation failure.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_ring_alloc_handle(
    int fd, const char *RBIPC_RESTRICT name, rbipc_shm_header_t *hdr,
    rbipc_slot_t *slots, void *ctrl_map, size_t ctrl_map_size, void *data_map,
    size_t data_size, uint32_t roles, bool is_creator,
    rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Probes, inspects, and validates a shared memory object's header and
 * layout.
 * @details Temporarily maps the first page of the shared memory object at @p fd
 * to inspect the header magic, ABI protocol version, and structural dimensions.
 * Recomputes the theoretical memory layout and verifies that it strictly
 * matches the header. A pre-map fstat(2) rejects objects truncated below the
 * layout size; @c rbipc_attach_fd_ex() repeats the check on the mapped state
 * to narrow the residual shrink race.
 *
 * @param[in]  fd         Shared memory file descriptor.
 * @param[in]  page_size  System virtual page size in bytes.
 * @param[out] out_layout Pointer to receive the verified memory geometry
 * layout.
 * @param[out] out_flags  Optional pointer to receive the validated header flags
 *                        snapshot (used to prevent attach-time TOCTOU).
 *
 * @return Status code indicating the outcome of the header inspection.
 * @retval RBIPC_OK        Header is valid and structural layout is consistent.
 * @retval RBIPC_ERR_INVAL Invalid magic, version mismatch, or corrupted
 * geometry fields.
 * @retval RBIPC_ERR_SYS   Failed to map the probe page.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_ring_probe_and_validate_header(
    int fd, size_t page_size, rbipc_layout_t *RBIPC_RESTRICT out_layout,
    uint32_t *RBIPC_RESTRICT out_flags);

/**
 * @brief Safely unmaps all virtual memory regions associated with a ring
 * handle.
 * @details Unmaps the shared data mapping and the control metadata mapping,
 *          nullifying their pointers in the ring structure.
 *
 * @param[in,out] ring Pointer to the ring handle whose mappings are to be
 * released.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_ring_unmap_regions(rbipc_ring_t *ring);

#endif /* RBIPC_RING_H */
