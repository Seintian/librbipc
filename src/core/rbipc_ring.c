/**
 * @file rbipc_ring.c
 * @brief Shared-memory lifecycle management, handle allocation, and
 * diagnostics.
 *
 * @details Implements ring initialization (@c rbipc_create, @c
 * rbipc_create_ex), multi-process attachment (@c rbipc_attach, @c
 * rbipc_attach_fd), cooperative shutdown signaling (@c rbipc_signal_shutdown),
 * resource teardown (@c rbipc_detach), and unlinking (@c rbipc_destroy).
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_ring.h"
#include "rbipc.h"
#include "rbipc_arch.h"
#include "rbipc_attr.h"
#include "rbipc_audit.h"
#include "rbipc_futex.h"
#include "rbipc_internal.h"
#include "rbipc_math.h"
#include "rbipc_predicate.h"
#include "rbipc_reactor.h"
#include "rbipc_shm.h"
#include "rbipc_slot.h"
#include "rbipc_sync.h"
#include "rbipc_vmem.h"

#include "rbipc_cxl.h"
#include "rbipc_mpk.h"
#include "rbipc_waitfree.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================================================================
 * Atomic Lifecycle Initialization and Teardown Subroutines
 * ============================================================================
 */

/**
 * @brief Validates ring creation parameters and resolves the rounded capacity.
 *
 * @param[in]  capacity Requested slot count.
 * @param[in]  slot_size Payload capacity per slot.
 * @param[out] out_cap   Rounded power-of-two capacity within bounds.
 * @return @ref RBIPC_OK on success, or an error code.
 */
static int rbipc_ring_validate_create_params(size_t capacity,
                                             uint32_t slot_size,
                                             uint32_t *RBIPC_RESTRICT out_cap) {
    if (capacity == 0 || !rbipc_is_valid_slot_size(slot_size)) {
        return RBIPC_ERR_INVAL;
    }
    if (capacity > (size_t)RBIPC_MAX_CAPACITY) {
        return RBIPC_ERR_OVERFLOW;
    }

    uint32_t cap = rbipc_round_up_pow2_32((uint32_t)capacity);
    if (cap == 0 || cap > RBIPC_MAX_CAPACITY) {
        return RBIPC_ERR_OVERFLOW;
    }
    if (cap < RBIPC_MIN_CAPACITY)
        cap = RBIPC_MIN_CAPACITY;
    *out_cap = cap;

    return RBIPC_OK;
}

/**
 * @brief Initializes structural header control words, geometry attributes, and
 * atomic counters.
 */
static void rbipc_ring_init_header_fields(
    rbipc_shm_header_t *RBIPC_RESTRICT hdr,
    const rbipc_layout_t *RBIPC_RESTRICT layout, uint32_t cap, uint32_t roles,
    uint32_t flags) {
    atomic_init(&hdr->magic, 0);
    hdr->version = htole32(RBIPC_VERSION);
    hdr->flags = htole32(flags & (RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED |
                                  RBIPC_FLAG_HUGETLB | RBIPC_FLAG_WAIT_FREE |
                                  RBIPC_FLAG_ISOLATED | RBIPC_FLAG_CXL |
                                  RBIPC_FLAG_SOA | RBIPC_FLAG_CACHE_REMAP));
    hdr->total_shm_size = htole64((uint64_t)layout->total_shm_size);
    hdr->data_offset = htole64((uint64_t)layout->data_offset);
    hdr->data_size = htole64((uint64_t)layout->data_size);
    hdr->capacity = htole32(cap);
    hdr->capacity_mask = htole32(cap - 1);
    hdr->slot_size = htole32(layout->aligned_slot_size);
    hdr->header_crc = htole32(rbipc_header_calc_crc(hdr));

    atomic_init(&hdr->write_ticket, 0);
    atomic_init(&hdr->read_ticket, 0);
    atomic_init(&hdr->futex_seq, 0);
    atomic_init(&hdr->futex_waiters, 0);
    atomic_init(&hdr->write_futex_seq, 0);
    atomic_init(&hdr->write_waiters, 0);
    atomic_init(&hdr->active_producers, (roles & RBIPC_ROLE_PRODUCER) ? 1 : 0);
    atomic_init(&hdr->active_consumers, (roles & RBIPC_ROLE_CONSUMER) ? 1 : 0);
    atomic_init(&hdr->shutdown_flag, 0);
    atomic_init(&hdr->eventfd_waiters, 0);
    atomic_init(&hdr->lease_timeout_ns, 0);
    atomic_init(&hdr->poisoned_slots_count, 0);
    atomic_init(&hdr->dead_producers_recovered, 0);
    atomic_init(&hdr->dead_consumers_recovered, 0);
    atomic_init(&hdr->leases_revoked_count, 0);
    atomic_init(&hdr->ticket_holes_healed, 0);
    atomic_init(&hdr->eventfd_signaled, 0);
    atomic_init(&hdr->active_help_requests, 0);
    atomic_init(&hdr->uintr_waiter_mask, 0);
    atomic_init(&hdr->uintr_peer_count, 0);
}

/**
 * @brief Atomically adjust participant counters by @p delta based on active
 * roles.
 * @details Shared by register (delta=+1) and deregister (delta=-1) paths.
 */
static void rbipc_ring_register_roles(rbipc_shm_header_t *hdr, uint32_t roles) {
    if (!hdr)
        return;
    if (roles & RBIPC_ROLE_PRODUCER) {
        atomic_fetch_add_explicit(&hdr->active_producers, 1U,
                                  memory_order_relaxed);
    }
    if (roles & RBIPC_ROLE_CONSUMER) {
        atomic_fetch_add_explicit(&hdr->active_consumers, 1U,
                                  memory_order_relaxed);
    }
}

/**
 * @brief Atomically decrement participant counters based on active roles.
 */
static void rbipc_ring_deregister_roles(rbipc_shm_header_t *hdr,
                                        uint32_t roles) {
    if (!hdr)
        return;
    if (roles & RBIPC_ROLE_PRODUCER) {
        atomic_fetch_sub_explicit(&hdr->active_producers, 1U,
                                  memory_order_relaxed);
    }
    if (roles & RBIPC_ROLE_CONSUMER) {
        atomic_fetch_sub_explicit(&hdr->active_consumers, 1U,
                                  memory_order_relaxed);
    }
}

/**
 * @brief Maps both metadata control region and single circular data buffer.
 */
static int rbipc_ring_map_regions(int fd, const rbipc_layout_t *layout,
                                  void **out_ctrl_map, void **out_data_map) {
    void *ctrl_map = nullptr;
    int rc = rbipc_vmem_map_ctrl(fd, layout->data_offset, &ctrl_map);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    void *data_map = nullptr;
    rc = rbipc_vmem_map_data(fd, layout->data_offset, layout->data_size,
                             &data_map);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_vmem_unmap_ctrl(ctrl_map, layout->data_offset);
        return rc;
    }

    *out_ctrl_map = ctrl_map;
    *out_data_map = data_map;
    return RBIPC_OK;
}

int rbipc_ring_alloc_handle(int fd, const char *RBIPC_RESTRICT name,
                            rbipc_shm_header_t *hdr, rbipc_slot_t *slots,
                            void *ctrl_map, size_t ctrl_map_size,
                            void *data_map, size_t data_size, uint32_t roles,
                            bool is_creator,
                            rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    if (RBIPC_UNLIKELY(!out_ring)) {
        return RBIPC_ERR_INVAL;
    }
    *out_ring = nullptr;

    void *raw = nullptr;
    if (RBIPC_UNLIKELY(posix_memalign(&raw, (size_t)RBIPC_CACHE_LINE,
                                      sizeof(rbipc_ring_t)) != 0 ||
                       !raw)) {
        return RBIPC_ERR_NOMEM;
    }
    rbipc_ring_t *ring = (rbipc_ring_t *)raw;
    memset(ring, 0, sizeof(rbipc_ring_t));
    static RBIPC_ATOMIC(uint64_t) s_next_handle_id = 1ULL;
    ring->handle_id = atomic_fetch_add_explicit(&s_next_handle_id, 1ULL,
                                                memory_order_relaxed);

    ring->fd = fd;
    if (name) {
        rbipc_str_copy(ring->name, sizeof(ring->name), name);
    }
    ring->hdr = hdr;
    ring->slots = slots;
    ring->ctrl_map = ctrl_map;
    ring->ctrl_map_size = ctrl_map_size;
    ring->data_map = data_map;
    ring->data_size = data_size;
    ring->roles = roles;
    ring->is_creator = is_creator;
    ring->cached_pid = getpid();
    if (hdr) {
        ring->cached_capacity = le32toh(hdr->capacity);
        ring->cached_capacity_mask = ring->cached_capacity - 1U;
        ring->cached_slot_size = le32toh(hdr->slot_size);
    }
    atomic_init(&ring->event_fd, -1);
    ring->owns_eventfd = false;
    atomic_init(&ring->wait_policy, RBIPC_WAIT_ADAPTIVE);
    uint32_t hdr_flags = hdr ? le32toh(hdr->flags) : 0;
    ring->is_trusted = (hdr_flags & RBIPC_FLAG_TRUSTED) != 0;
    ring->is_packed = (hdr_flags & RBIPC_FLAG_PACKED) != 0;
    ring->is_hugetlb = (hdr_flags & RBIPC_FLAG_HUGETLB) != 0;
    ring->is_wait_free = (hdr_flags & RBIPC_FLAG_WAIT_FREE) != 0;
    ring->is_isolated = (hdr_flags & RBIPC_FLAG_ISOLATED) != 0;
    ring->is_cxl = (hdr_flags & RBIPC_FLAG_CXL) != 0;
    ring->is_soa = (hdr_flags & RBIPC_FLAG_SOA) != 0;
    ring->is_cache_remapped = (hdr_flags & RBIPC_FLAG_CACHE_REMAP) != 0;
    ring->remap_shift_hi = 0U;
    ring->remap_shift_lo = 0U;
    ring->remap_line_mask = 0U;
    if (ring->is_cache_remapped && ring->cached_capacity > 0U) {
        const uint32_t entries_per_line =
            (uint32_t)(RBIPC_CACHE_LINE / sizeof(uint64_t));
        if (ring->cached_capacity >= (2U * entries_per_line)) {
            uint32_t shift_lo = rbipc_ctz_32(entries_per_line);
            uint32_t shift_hi = rbipc_ctz_32(ring->cached_capacity) - shift_lo;
            ring->remap_shift_lo = (uint8_t)shift_lo;
            ring->remap_shift_hi = (uint8_t)shift_hi;
            ring->remap_line_mask = (1U << shift_hi) - 1U;
        }
    }
    ring->soa_seqs = nullptr;
    ring->soa_lens = nullptr;
    if (ring->is_soa && ring->hdr && ring->slots) {
        size_t help_bytes =
            ring->is_wait_free
                ? ((size_t)RBIPC_HELP_MAX_PEERS * sizeof(rbipc_help_slot_t))
                : 0U;
        rbipc_calc_soa_ptrs(ring->slots, ring->cached_capacity, help_bytes,
                            &ring->soa_seqs, &ring->soa_lens);
    }
    ring->data_pkey = -1;
    ring->help_slot_index = UINT32_MAX;

    if (ring->is_wait_free && ring->hdr && ring->slots) {
        ring->help_slots =
            (rbipc_help_slot_t *)((char *)ring->slots +
                                  ((size_t)ring->cached_capacity *
                                   sizeof(rbipc_slot_t)));
        int wf_rc = rbipc_waitfree_register_peer(ring);
        if (RBIPC_UNLIKELY(wf_rc != RBIPC_OK)) {
            free(ring);
            return wf_rc;
        }
    }

    if (ring->is_isolated) {
        int mpk_rc = rbipc_mpk_init(ring);
        if (RBIPC_UNLIKELY(mpk_rc != RBIPC_OK)) {
            if (ring->is_wait_free) {
                rbipc_waitfree_unregister_peer(ring);
            }
            free(ring);
            return mpk_rc;
        }
    }

    rbipc_sync_init_process();

    *out_ring = ring;
    return RBIPC_OK;
}

/**
 * @brief Re-verifies that a shared memory object has not been truncated below
 * the total size required by the validated layout.
 * @details Named POSIX shared memory objects cannot be file-sealed
 *          (fcntl(2) @c F_ADD_SEALS fails outside memfd backing), so a peer
 *          with write access to the object may ftruncate(2) it concurrently
 *          with attach or creation. Any access to tail pages beyond the new
 *          end-of-file raises SIGBUS and crashes the process (local DoS; no
 *          memory unsafety). Re-reading the size after the regions are mapped
 *          narrows the residual race but cannot eliminate it: a truncation
 *          after this check can still SIGBUS on a later page touch. Fully
 *          closing it would require sealable backing (memfd_create +
 *          F_SEAL_SHRINK), which named shm_open objects do not provide — an
 *          OS-level limitation documented here rather than papered over
 *          (no-workaround policy).
 *
 * @param[in] fd             Shared memory file descriptor.
 * @param[in] total_shm_size Total size the mapped layout requires.
 *
 * @return @ref RBIPC_OK if a regular file still covers the layout,
 *         @ref RBIPC_ERR_INVAL if it shrank below it.
 */
static int rbipc_ring_check_shm_size(int fd, size_t total_shm_size) {
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (RBIPC_UNLIKELY(st.st_size < 0 ||
                           (size_t)st.st_size < total_shm_size)) {
            return RBIPC_ERR_INVAL;
        }
    }
    return RBIPC_OK;
}

static void rbipc_ring_abort_create(int fd, const char *name, void *ctrl_map,
                                    size_t ctrl_size, void *data_map,
                                    size_t data_size) {
    if (data_map && data_size > 0) {
        rbipc_vmem_unmap_data(data_map, data_size);
    }
    if (ctrl_map && ctrl_size > 0) {
        rbipc_vmem_unmap_ctrl(ctrl_map, ctrl_size);
    }
    if (fd >= 0) {
        rbipc_shm_close(fd);
    }
    if (name) {
        rbipc_shm_unlink(name);
    }
}

/* ============================================================================
 * Public Creation and Attachment Lifecycle API
 * ============================================================================
 */

/**
 * @brief Allocate, map, and initialize a complete ring buffer instance.
 */
int rbipc_ring_init_and_format_fd(int fd, const char *name, size_t capacity,
                                  uint32_t slot_size, uint32_t flags,
                                  uint32_t roles, size_t page_size,
                                  rbipc_ring_t **out_ring) {
    if (RBIPC_UNLIKELY(!out_ring || capacity == 0 || slot_size == 0)) {
        rbipc_ring_abort_create(fd, name, nullptr, 0, nullptr, 0);
        return RBIPC_ERR_INVAL;
    }
    uint32_t cap = 0;
    int rc = rbipc_ring_validate_create_params(capacity, slot_size, &cap);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_ring_abort_create(fd, name, nullptr, 0, nullptr, 0);
        return rc;
    }

    rbipc_layout_t layout;
    rc = rbipc_shm_calc_layout_ex(cap, slot_size, page_size, flags, &layout);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_ring_abort_create(fd, name, nullptr, 0, nullptr, 0);
        return rc;
    }

    void *ctrl_map = nullptr;
    void *data_map = nullptr;
    rc = rbipc_ring_map_regions(fd, &layout, &ctrl_map, &data_map);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_ring_abort_create(fd, name, nullptr, 0, nullptr, 0);
        return rc;
    }

    /* Same post-map shrink re-check as the attach path: the creator's own
     * ftruncate() in rbipc_shm_create_ex() can be raced by a peer on unsealed
     * named shm objects between creation and this mapping. Sealed memfd and
     * non-regular DAX devices cannot shrink, so the check is a no-op there. */
    rc = rbipc_ring_check_shm_size(fd, layout.total_shm_size);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_ring_abort_create(fd, name, ctrl_map, layout.data_offset,
                                data_map, layout.data_size);
        return rc;
    }

    rbipc_shm_header_t *hdr = (rbipc_shm_header_t *)ctrl_map;
    rbipc_ring_init_header_fields(hdr, &layout, cap, roles, flags);

    rbipc_slot_t *slots =
        (rbipc_slot_t *)((char *)ctrl_map + sizeof(rbipc_shm_header_t));
    bool is_packed = (flags & RBIPC_FLAG_PACKED) != 0;
    rbipc_slot_init_table_ex(slots, cap, is_packed);
    if (flags & RBIPC_FLAG_CACHE_REMAP) {
        for (uint32_t t = 0; t < cap; ++t) {
            uint32_t idx = rbipc_hdr_slot_idx(hdr, (uint64_t)t);
            uint64_t init_seq = is_packed
                                    ? rbipc_slot_pack(t, 0, RBIPC_SLOT_EMPTY)
                                    : (uint64_t)t;
            atomic_init(&slots[idx].sequence, init_seq);
        }
    }

    if (flags & RBIPC_FLAG_WAIT_FREE) {
        rbipc_help_slot_t *help_slots =
            (rbipc_help_slot_t *)((char *)slots +
                                  ((size_t)cap * sizeof(rbipc_slot_t)));
        rbipc_waitfree_init_table(help_slots, RBIPC_HELP_MAX_PEERS);
    }

    if (flags & RBIPC_FLAG_SOA) {
        RBIPC_ATOMIC(uint64_t) *soa_seqs = nullptr;
        RBIPC_ATOMIC(uint32_t) *soa_lens = nullptr;
        size_t help_bytes =
            (flags & RBIPC_FLAG_WAIT_FREE)
                ? ((size_t)RBIPC_HELP_MAX_PEERS * sizeof(rbipc_help_slot_t))
                : 0U;
        rbipc_calc_soa_ptrs(slots, cap, help_bytes, &soa_seqs, &soa_lens);
        for (uint32_t t = 0; t < cap; ++t) {
            uint32_t idx = rbipc_hdr_slot_idx(hdr, (uint64_t)t);
            uint64_t init_seq = is_packed
                                    ? rbipc_slot_pack(t, 0, RBIPC_SLOT_EMPTY)
                                    : (uint64_t)t;
            atomic_init(&soa_seqs[idx], init_seq);
            atomic_init(&soa_lens[idx], 0);
        }
    }

    if (flags & RBIPC_FLAG_CXL) {
        char *p = (char *)ctrl_map;
        for (size_t off = 0; off < layout.data_offset;
             off += RBIPC_CACHE_LINE) {
            rbipc_clwb(p + off);
        }
        rbipc_clwb_fence();
    }

    rbipc_ring_t *ring = nullptr;
    rc = rbipc_ring_alloc_handle(fd, name, hdr, slots, ctrl_map,
                                 layout.data_offset, data_map, layout.data_size,
                                 roles, true, &ring);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_ring_abort_create(fd, name, ctrl_map, layout.data_offset,
                                data_map, layout.data_size);
        return rc;
    }

    /* Publish magic sentinel as the final step with release semantics */
    atomic_store_explicit(&hdr->magic, htole64(RBIPC_MAGIC),
                          memory_order_release);
    if (flags & RBIPC_FLAG_CXL) {
        rbipc_clwb(&hdr->magic);
        rbipc_clwb_fence();
    }

    *out_ring = ring;
    return RBIPC_OK;
}

static int rbipc_ring_create_instance(const char *name, size_t capacity,
                                      uint32_t slot_size, uint32_t flags,
                                      mode_t mode, uint32_t roles,
                                      size_t page_size,
                                      rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    uint32_t cap = 0;
    int rc = rbipc_ring_validate_create_params(capacity, slot_size, &cap);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    rbipc_layout_t layout;
    rc = rbipc_shm_calc_layout_ex(cap, slot_size, page_size, flags, &layout);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    int fd = -1;
    uint32_t shm_flags = flags & (RBIPC_CREATE_OVERWRITE | RBIPC_SHM_ANON |
                                  RBIPC_SHM_NAMED | RBIPC_FLAG_HUGETLB);
    rc = rbipc_shm_create_ex(name, layout.total_shm_size, shm_flags, mode, &fd);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    int seal_rc = rbipc_shm_seal(fd);
    if (RBIPC_UNLIKELY(seal_rc != RBIPC_OK && seal_rc != RBIPC_ERR_NOTSUP)) {
        close(fd);
        if ((flags & RBIPC_SHM_NAMED) ||
            (!(flags & RBIPC_SHM_ANON) && name != nullptr)) {
            rbipc_shm_unlink(name);
        }
        return seal_rc;
    }

    bool is_named = (flags & RBIPC_SHM_NAMED) ||
                    (!(flags & RBIPC_SHM_ANON) && name != nullptr);
    const char *effective_name = is_named ? name : nullptr;

    return rbipc_ring_init_and_format_fd(fd, effective_name, capacity,
                                         slot_size, flags, roles, page_size,
                                         out_ring);
}

RBIPC_LEAF
int rbipc_create_ex(const char *RBIPC_RESTRICT name, size_t capacity,
                    uint32_t slot_size, uint32_t flags, mode_t mode,
                    rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    if (RBIPC_UNLIKELY(!out_ring)) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY((flags & ~RBIPC_KNOWN_CREATE_FLAGS) != 0)) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY((flags & RBIPC_SHM_ANON) && (flags & RBIPC_SHM_NAMED))) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY((flags & RBIPC_FLAG_HUGETLB) &&
                       (flags & RBIPC_SHM_NAMED))) {
        return RBIPC_ERR_INVAL;
    }
    if (RBIPC_UNLIKELY((flags & RBIPC_FLAG_PACKED) &&
                       slot_size > RBIPC_PACKED_MAX_LEN)) {
        return RBIPC_ERR_INVAL;
    }
    uint32_t roles = flags & (RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                              RBIPC_ROLE_MONITOR);
    if (roles == 0) {
        roles = RBIPC_ROLE_PRODUCER;
    }

    /* Handle HugeTLB (dynamic system huge-page size) request with graceful
     * fallback only on HugeTLB unavailability/allocation errors. */
    if (flags & RBIPC_FLAG_HUGETLB) {
        if (rbipc_shm_hugetlb_available()) {
            int h_rc = rbipc_ring_create_instance(
                name, capacity, slot_size, flags, mode, roles,
                rbipc_huge_page_size(), out_ring);
            if (h_rc == RBIPC_OK ||
                (h_rc != RBIPC_ERR_NOTSUP && h_rc != RBIPC_ERR_NOMEM &&
                 h_rc != RBIPC_ERR_SYS)) {
                return h_rc;
            }
        }
        /* Graceful fallback: clear RBIPC_FLAG_HUGETLB and proceed with standard
         * base pages */
        flags &= ~RBIPC_FLAG_HUGETLB;
    }

    return rbipc_ring_create_instance(name, capacity, slot_size, flags, mode,
                                      roles, rbipc_page_size(), out_ring);
}

RBIPC_LEAF
int rbipc_create(const char *RBIPC_RESTRICT name, size_t capacity,
                 uint32_t slot_size, rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    return rbipc_create_ex(name, capacity, slot_size, RBIPC_CREATE_EXCL, 0,
                           out_ring);
}

RBIPC_LEAF
int rbipc_create_anon(size_t capacity, uint32_t slot_size,
                      rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    return rbipc_create_ex(nullptr, capacity, slot_size,
                           RBIPC_CREATE_EXCL | RBIPC_SHM_ANON, 0, out_ring);
}

int rbipc_ring_probe_and_validate_header(
    int fd, size_t page_size, rbipc_layout_t *RBIPC_RESTRICT out_layout,
    uint32_t *RBIPC_RESTRICT out_flags) {
    void *probe_map = nullptr;
    size_t probe_size = page_size;
    int rc = rbipc_vmem_map_ctrl(fd, probe_size, &probe_map);
    if (rc != RBIPC_OK) {
        probe_size = rbipc_huge_page_size();
        rc = rbipc_vmem_map_ctrl(fd, probe_size, &probe_map);
        if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
            return rc;
        }
    }

    const rbipc_shm_header_t *hdr_check = (const rbipc_shm_header_t *)probe_map;
    if (RBIPC_UNLIKELY(!rbipc_header_is_valid(hdr_check))) {
        rbipc_vmem_unmap_ctrl(probe_map, probe_size);
        return RBIPC_ERR_INVAL;
    }

    size_t data_offset = (size_t)le64toh(hdr_check->data_offset);
    size_t data_size = (size_t)le64toh(hdr_check->data_size);
    size_t total_shm_size = (size_t)le64toh(hdr_check->total_shm_size);
    uint32_t cap = le32toh(hdr_check->capacity);
    uint32_t slot_size = le32toh(hdr_check->slot_size);
    uint32_t hdr_flags = le32toh(hdr_check->flags);

    rbipc_vmem_unmap_ctrl(probe_map, probe_size);

    size_t effective_page_size =
        (hdr_flags & RBIPC_FLAG_HUGETLB) ? rbipc_huge_page_size() : page_size;
    rc = rbipc_shm_calc_layout_ex(cap, slot_size, effective_page_size,
                                  hdr_flags, out_layout);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK ||
                       out_layout->data_offset != data_offset ||
                       out_layout->data_size != data_size ||
                       out_layout->total_shm_size != total_shm_size)) {
        return RBIPC_ERR_INVAL;
    }

    rc = rbipc_ring_check_shm_size(fd, out_layout->total_shm_size);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    if (out_flags) {
        *out_flags = hdr_flags;
    }
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_attach_fd_ex(int fd, uint32_t role_flags,
                       rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    if (RBIPC_UNLIKELY(!rbipc_is_valid_fd(fd) || !out_ring)) {
        return RBIPC_ERR_INVAL;
    }
    uint32_t known_roles =
        RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER | RBIPC_ROLE_MONITOR;
    if (RBIPC_UNLIKELY(role_flags == 0 || (role_flags & ~known_roles) != 0)) {
        return RBIPC_ERR_INVAL;
    }

    size_t page_size = rbipc_page_size();

    rbipc_layout_t layout;
    uint32_t probed_flags = 0;
    int rc = rbipc_ring_probe_and_validate_header(fd, page_size, &layout,
                                                  &probed_flags);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    void *ctrl_map = nullptr;
    void *data_map = nullptr;
    rc = rbipc_ring_map_regions(fd, &layout, &ctrl_map, &data_map);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    rbipc_shm_header_t *hdr = (rbipc_shm_header_t *)ctrl_map;
    /* Residual shrink-TOCTOU (SEC-03, M-o): the pre-map fstat in
     * rbipc_ring_probe_and_validate_header() can be raced by a peer
     * ftruncate(2) on an unsealed named shm object between the size check and
     * the mmap() above; touching truncated tail pages would raise SIGBUS.
     * Re-verify the size on the mapped state BEFORE the first header
     * dereference below (matching the create-path order). This narrows (does
     * not eliminate) the window — see rbipc_ring_check_shm_size() for the
     * OS-level limitation. */
    rc = rbipc_ring_check_shm_size(fd, layout.total_shm_size);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_vmem_unmap_data(data_map, layout.data_size);
        rbipc_vmem_unmap_ctrl(ctrl_map, layout.data_offset);
        return rc;
    }
    /* Close probe-to-map TOCTOU: re-verify immutable header geometry and flags
     * on the live mapping before allocating the handle or computing SoA/help
     * offsets. */
    if (RBIPC_UNLIKELY(!rbipc_header_is_valid(hdr) ||
                       le32toh(hdr->capacity) != layout.capacity ||
                       le32toh(hdr->slot_size) != layout.aligned_slot_size ||
                       le64toh(hdr->data_offset) != layout.data_offset ||
                       le64toh(hdr->data_size) != layout.data_size ||
                       le32toh(hdr->flags) != probed_flags)) {
        rbipc_vmem_unmap_data(data_map, layout.data_size);
        rbipc_vmem_unmap_ctrl(ctrl_map, layout.data_offset);
        return RBIPC_ERR_INVAL;
    }
    rbipc_slot_t *slots =
        (rbipc_slot_t *)((char *)ctrl_map + sizeof(rbipc_shm_header_t));

    rbipc_ring_t *ring = nullptr;
    rc = rbipc_ring_alloc_handle(fd, nullptr, hdr, slots, ctrl_map,
                                 layout.data_offset, data_map, layout.data_size,
                                 role_flags, false, &ring);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_vmem_unmap_data(data_map, layout.data_size);
        rbipc_vmem_unmap_ctrl(ctrl_map, layout.data_offset);
        return rc;
    }

    rbipc_ring_register_roles(hdr, role_flags);

    *out_ring = ring;
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_attach_fd(int fd, rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    return rbipc_attach_fd_ex(fd, RBIPC_ROLE_CONSUMER, out_ring);
}

RBIPC_LEAF
int rbipc_attach_ex(const char *RBIPC_RESTRICT name, uint32_t role_flags,
                    rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    if (RBIPC_UNLIKELY(!name || !out_ring)) {
        return RBIPC_ERR_INVAL;
    }
    uint32_t known_roles =
        RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER | RBIPC_ROLE_MONITOR;
    if (RBIPC_UNLIKELY(role_flags == 0 || (role_flags & ~known_roles) != 0)) {
        return RBIPC_ERR_INVAL;
    }

    int fd = -1;
    int rc = rbipc_shm_open(name, &fd);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        return rc;
    }

    rc = rbipc_attach_fd_ex(fd, role_flags, out_ring);
    if (RBIPC_UNLIKELY(rc != RBIPC_OK)) {
        rbipc_shm_close(fd);
        return rc;
    }

    rbipc_str_copy((*out_ring)->name, sizeof((*out_ring)->name), name);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_attach(const char *RBIPC_RESTRICT name,
                 rbipc_ring_t **RBIPC_RESTRICT out_ring) {
    return rbipc_attach_ex(name, RBIPC_ROLE_CONSUMER, out_ring);
}

RBIPC_LEAF
void rbipc_ring_unmap_regions(rbipc_ring_t *ring) {
    if (!ring)
        return;

    /*
     * If the regions were permanently sealed via mseal(2), munmap() must be
     * skipped: mseal makes the VMA permanently un-unmappable and munmap() would
     * fail with EPERM. The sealed virtual address range is reserved for the
     * process lifetime by design; we only release the ring handle below.
     */
    if (!ring->is_sealed && ring->data_map && ring->data_size > 0) {
        rbipc_vmem_unmap_data(ring->data_map, ring->data_size);
        ring->data_map = nullptr;
    }

    if (!ring->is_sealed && ring->ctrl_map && ring->ctrl_map_size > 0) {
        rbipc_vmem_unmap_ctrl(ring->ctrl_map, ring->ctrl_map_size);
        ring->ctrl_map = nullptr;
    }
}

RBIPC_LEAF
int rbipc_detach(rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_reactor_cleanup(ring);

    if (ring->is_wait_free) {
        rbipc_waitfree_unregister_peer(ring);
    }
    if (ring->is_isolated) {
        rbipc_mpk_destroy(ring);
    }

    if (ring->hdr) {
        rbipc_ring_deregister_roles(ring->hdr, ring->roles);
    }

    rbipc_ring_unmap_regions(ring);

    if (ring->fd >= 0) {
        rbipc_shm_close(ring->fd);
        ring->fd = -1;
    }

    free(ring);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_destroy(const char *name) {
    return rbipc_shm_unlink(name);
}

RBIPC_LEAF
int rbipc_signal_shutdown(rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return RBIPC_ERR_INVAL;
    }

    atomic_store_explicit(&ring->hdr->shutdown_flag, 1, memory_order_release);
    rbipc_sync_wake_all(&ring->hdr->futex_seq, &ring->hdr->futex_waiters);
    rbipc_sync_wake_all(&ring->hdr->write_futex_seq, &ring->hdr->write_waiters);
    rbipc_futex_wake(&ring->hdr->shutdown_flag, INT32_MAX);
    if (RBIPC_UNLIKELY(ring->is_cxl)) {
        /* Flush AFTER the wake path so the bumped futex sequence/waiter
         * counters are persisted too (A-F16): flushing only shutdown_flag
         * before the wakes left the woken words stale on CXL media. The
         * reactor latch word is flushed by rbipc_reactor_signal itself. */
        rbipc_clwb(&ring->hdr->shutdown_flag);
        rbipc_clwb(&ring->hdr->futex_seq);
        rbipc_clwb(&ring->hdr->futex_waiters);
        rbipc_clwb(&ring->hdr->write_futex_seq);
        rbipc_clwb(&ring->hdr->write_waiters);
        rbipc_clwb_fence();
    }
    rbipc_reactor_signal(ring);
    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_shutdown(rbipc_ring_t *ring) {
    return rbipc_signal_shutdown(ring);
}

RBIPC_LEAF
uint32_t rbipc_get_slot_size(const rbipc_ring_t *ring) {
    return ring ? ring->cached_slot_size : 0;
}

RBIPC_LEAF
uint32_t rbipc_get_capacity(const rbipc_ring_t *ring) {
    return ring ? ring->cached_capacity : 0;
}

RBIPC_LEAF
int rbipc_get_fd(const rbipc_ring_t *ring) {
    return ring ? ring->fd : -1;
}

RBIPC_LEAF
bool rbipc_ring_is_trusted(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_trusted;
}

RBIPC_LEAF
bool rbipc_ring_is_packed(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_packed;
}

RBIPC_LEAF
bool rbipc_ring_is_hugetlb(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_hugetlb;
}

RBIPC_LEAF
bool rbipc_ring_is_wait_free(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_wait_free;
}

RBIPC_LEAF
bool rbipc_ring_is_isolated(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_isolated;
}

RBIPC_LEAF
bool rbipc_ring_is_soa(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_soa;
}

RBIPC_LEAF
bool rbipc_ring_is_cache_remapped(const rbipc_ring_t *ring) {
    return ring != nullptr && ring->is_cache_remapped;
}

RBIPC_LEAF
int rbipc_get_stats(const rbipc_ring_t *RBIPC_RESTRICT ring,
                    rbipc_stats_t *RBIPC_RESTRICT out_stats) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !out_stats)) {
        return RBIPC_ERR_INVAL;
    }

    rbipc_shm_header_t *hdr = ring->hdr;
    /* Zero-Trust (M-e): report the attach-time validated cached capacity,
     * never the live shared hdr->capacity, which an attached peer can rewrite
     * (CRC included) to poison telemetry and the backlog clamp. */
    out_stats->total_shm_size = le64toh(hdr->total_shm_size);
    out_stats->data_size = le64toh(hdr->data_size);
    out_stats->capacity = ring->cached_capacity;
    out_stats->slot_size = ring->cached_slot_size;
    uint64_t wt =
        atomic_load_explicit(&hdr->write_ticket, memory_order_relaxed);
    uint64_t rt = atomic_load_explicit(&hdr->read_ticket, memory_order_relaxed);
    out_stats->write_ticket = wt;
    out_stats->read_ticket = rt;
    out_stats->active_producers =
        atomic_load_explicit(&hdr->active_producers, memory_order_relaxed);
    out_stats->active_consumers =
        atomic_load_explicit(&hdr->active_consumers, memory_order_relaxed);
    out_stats->futex_waiters =
        atomic_load_explicit(&hdr->futex_waiters, memory_order_relaxed);
    out_stats->write_waiters =
        atomic_load_explicit(&hdr->write_waiters, memory_order_relaxed);
    out_stats->eventfd_waiters = (uint32_t)atomic_load_explicit(
        &hdr->eventfd_waiters, memory_order_relaxed);
    out_stats->lease_timeout_ns =
        atomic_load_explicit(&hdr->lease_timeout_ns, memory_order_relaxed);
    out_stats->poisoned_slots_count =
        atomic_load_explicit(&hdr->poisoned_slots_count, memory_order_relaxed);
    out_stats->dead_producers_recovered = atomic_load_explicit(
        &hdr->dead_producers_recovered, memory_order_relaxed);
    out_stats->dead_consumers_recovered = atomic_load_explicit(
        &hdr->dead_consumers_recovered, memory_order_relaxed);
    out_stats->leases_revoked_count =
        atomic_load_explicit(&hdr->leases_revoked_count, memory_order_relaxed);
    out_stats->ticket_holes_healed =
        atomic_load_explicit(&hdr->ticket_holes_healed, memory_order_relaxed);
    out_stats->is_shutdown =
        (atomic_load_explicit(&hdr->shutdown_flag, memory_order_relaxed) != 0);

    uint64_t raw_backlog = (wt > rt) ? (wt - rt) : 0;
    out_stats->backlog = (raw_backlog > (uint64_t)out_stats->capacity)
                             ? (uint64_t)out_stats->capacity
                             : raw_backlog;

    return RBIPC_OK;
}

/**
 * @brief Read the lifecycle state word of a slot, honoring the ring descriptor
 * layout.
 *
 * @details In packed mode the state lives in the low nibble of the packed
 * sequence word; otherwise it is stored in the dedicated @c state field. This
 * isolates the layout-dependent read so callers can iterate slots uniformly.
 *
 * @param[in] ring Ring handle providing descriptor layout flags.
 * @param[in] idx  Slot index within the ring.
 * @param[in] cap  Ring slot capacity.
 * @return The slot lifecycle state (@ref RBIPC_SLOT_EMPTY, ...).
 */
static uint32_t rbipc_slot_state_word(const rbipc_ring_t *ring, uint32_t idx,
                                      uint32_t cap) {
    if (ring->is_packed) {
        uint64_t word = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                             memory_order_relaxed);
        return rbipc_slot_unpack_state(word);
    }
    if (ring->is_trusted) {
        /* Trusted unpacked mode never writes slot->state on the hot path;
         * derive state from sequence parity relative to physical slot index:
         * vacant/empty slots have rbipc_ring_slot_idx(ring, seq) == idx,
         * committed slots have rbipc_ring_slot_idx(ring, seq - 1) == idx. */
        uint64_t seq = atomic_load_explicit(rbipc_ring_seq_ptr(ring, idx),
                                            memory_order_relaxed);
        (void)cap;
        if (rbipc_ring_slot_idx(ring, seq - 1ULL) == idx) {
            return RBIPC_SLOT_COMMITTED;
        }
        return RBIPC_SLOT_EMPTY;
    }
    return atomic_load_explicit(&ring->slots[idx].state, memory_order_relaxed);
}

/**
 * @brief Track an active consumer lease on a slot, updating aggregate lease
 * stats.
 *
 * @param[in,out] stats  Slot statistics accumulator.
 * @param[in]     slot   Slot descriptor holding the lease.
 * @param[in]     now_ns Current monotonic timestamp.
 */
static void rbipc_slot_stats_track_lease(rbipc_slot_stats_t *stats,
                                         const rbipc_slot_t *slot,
                                         uint64_t now_ns) {
    uint32_t cpid =
        atomic_load_explicit(&slot->consumer_pid, memory_order_relaxed);
    if (cpid == 0) {
        return;
    }
    uint64_t acq_ts =
        atomic_load_explicit(&slot->acquire_timestamp_ns, memory_order_relaxed);
    if (acq_ts == 0) {
        return;
    }
    stats->active_leased_slots++;
    if (now_ns > acq_ts) {
        uint64_t elapsed = now_ns - acq_ts;
        if (elapsed > stats->max_lease_elapsed_ns) {
            stats->max_lease_elapsed_ns = elapsed;
        }
    }
}

RBIPC_LEAF
int rbipc_get_slot_stats(const rbipc_ring_t *RBIPC_RESTRICT ring,
                         rbipc_slot_stats_t *RBIPC_RESTRICT out_slot_stats) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !ring->slots ||
                       !out_slot_stats)) {
        return RBIPC_ERR_INVAL;
    }

    /* Zero-Trust: iterate only over the attach-time validated cached
     * capacity. Re-reading the live shared hdr->capacity would let an
     * attached peer (who can rewrite it, CRC included) drive this loop out
     * of the bounds of the arrays sized by cached_capacity — and would
     * publish the attacker-controlled value in out_slot_stats->capacity. */
    uint32_t cap = ring->cached_capacity;
    memset(out_slot_stats, 0, sizeof(*out_slot_stats));
    out_slot_stats->capacity = cap;

    uint64_t now_ns = rbipc_clock_monotonic_ns();

    /*
     * Microarchitectural Optimization: Branchless Histogramming.
     * Slot lifecycle states [0, 4] are counted via direct array index
     * increments
     * (`state_counts[state & 7U]++`), converting 5 conditional branch paths
     * into a single ALU load/add/store and eliminating branch misprediction
     * penalties.
     */
    uint32_t state_counts[8] = RBIPC_ZERO_INIT;

    for (uint32_t i = 0; i < cap; ++i) {
        rbipc_slot_t *slot = &ring->slots[i];
        uint32_t state = rbipc_slot_state_word(ring, i, cap);
        state_counts[state & 7U]++;
        rbipc_slot_stats_track_lease(out_slot_stats, slot, now_ns);
    }

    out_slot_stats->empty_count = state_counts[RBIPC_SLOT_EMPTY];
    out_slot_stats->reserving_count = state_counts[RBIPC_SLOT_RESERVING];
    out_slot_stats->reserved_count = state_counts[RBIPC_SLOT_RESERVED];
    out_slot_stats->committed_count = state_counts[RBIPC_SLOT_COMMITTED];
    out_slot_stats->poisoned_count = state_counts[RBIPC_SLOT_POISONED];

    return RBIPC_OK;
}

RBIPC_LEAF
int rbipc_set_wait_policy(rbipc_ring_t *ring, uint32_t policy) {
    if (RBIPC_UNLIKELY(!ring)) {
        return RBIPC_ERR_INVAL;
    }
    uint32_t valid_mask =
        RBIPC_WAIT_ZERO_SPIN | RBIPC_WAIT_ADAPTIVE | RBIPC_WAIT_HW_MONITOR;
    if (RBIPC_UNLIKELY((policy & ~valid_mask) != 0)) {
        return RBIPC_ERR_INVAL;
    }
    /* Release store (M-f): waiters on other threads read the policy with
     * atomic loads, so a concurrent set_wait_policy is well-defined. */
    atomic_store_explicit(&ring->wait_policy, policy, memory_order_release);
    return RBIPC_OK;
}

RBIPC_LEAF
uint32_t rbipc_get_wait_policy(const rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring)) {
        return RBIPC_WAIT_ADAPTIVE;
    }
    return atomic_load_explicit(&ring->wait_policy, memory_order_relaxed);
}

RBIPC_LEAF
int rbipc_set_lease_timeout(rbipc_ring_t *ring, uint64_t lease_timeout_ns) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return RBIPC_ERR_INVAL;
    }
    atomic_store_explicit(&ring->hdr->lease_timeout_ns, lease_timeout_ns,
                          memory_order_release);
    return RBIPC_OK;
}

RBIPC_LEAF
uint64_t rbipc_get_lease_timeout(const rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr)) {
        return 0;
    }
    return atomic_load_explicit(&ring->hdr->lease_timeout_ns,
                                memory_order_acquire);
}

RBIPC_LEAF
int rbipc_revoke_expired_leases(rbipc_ring_t *ring) {
    if (RBIPC_UNLIKELY(!ring || !ring->hdr || !ring->slots)) {
        return RBIPC_ERR_INVAL;
    }
    return rbipc_audit_revoke_expired_leases_ex(
        ring->hdr, ring->slots, ring->is_soa ? ring->soa_seqs : nullptr,
        ring->cached_capacity, ring->is_soa && ring->is_trusted);
}
