/**
 * @file rbipc_audit.c
 * @brief Implementation of peer auditing, crash recovery, and lease
 * reclamation.
 *
 * @details Implements process liveness auditing, dead producer crash poisoning,
 * dead consumer recycling, orphaned ticket-hole healing, and consumer lease
 * timeouts.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_audit.h"
#include "rbipc_arch.h"
#include "rbipc_cxl.h"
#include "rbipc_internal.h"
#include "rbipc_predicate.h"
#include "rbipc_slot.h"
#include "rbipc_sync.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#if defined(__NR_pidfd_open)
#define SYS_pidfd_open __NR_pidfd_open
#elif defined(__mips__)
#define SYS_pidfd_open 4434
#elif defined(__alpha__)
#define SYS_pidfd_open 544
#elif defined(__x86_64__) || defined(__aarch64__) || defined(__i386__) ||      \
    defined(__riscv) || defined(__powerpc__) || defined(__s390x__)
#define SYS_pidfd_open 434
#endif
#endif

RBIPC_LEAF
bool rbipc_audit_is_peer_alive(pid_t pid) {
    if (RBIPC_UNLIKELY(pid <= 0))
        return false;

#ifdef SYS_pidfd_open
    /* Modern Linux 5.3+ process descriptor auditing to eliminate PID recycling
     * races */
    int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pfd >= 0) {
        struct pollfd fds = {.fd = pfd, .events = POLLIN, .revents = 0};
        int ret = poll(&fds, 1, 0);
        close(pfd);
        uint32_t revents = (uint32_t)(uint16_t)fds.revents;
        uint32_t poll_mask =
            (uint32_t)POLLIN | (uint32_t)POLLHUP | (uint32_t)POLLERR;
        if (ret > 0 && (revents & poll_mask) != 0U) {
            return false; /* Process has terminated / exited */
        }
        if (ret == 0) {
            return true; /* Process is alive and running */
        }
    } else if (errno == ESRCH) {
        return false; /* Process does not exist */
    }
#endif

    /* Graceful fallback for older kernels (<= 5.2) or restricted environments
     */
    if (kill(pid, 0) == 0) {
        return true;
    }
    return errno != ESRCH;
}

/**
 * @brief Mirror a recovered slot sequence into @p soa_seq and flush CXL cache
 *        lines when @c RBIPC_FLAG_CXL is active.
 */
RBIPC_INLINE void rbipc_audit_sync_soa_and_cxl(rbipc_shm_header_t *hdr,
                                               rbipc_slot_t *slot,
                                               RBIPC_ATOMIC(uint64_t) *
                                                   soa_seq) {
    if (RBIPC_UNLIKELY(soa_seq != nullptr)) {
        uint64_t new_seq =
            atomic_load_explicit(&slot->sequence, memory_order_acquire);
        atomic_store_explicit(soa_seq, new_seq, memory_order_release);
    }
    if (RBIPC_UNLIKELY((le32toh(hdr->flags) & RBIPC_FLAG_CXL) != 0U)) {
        rbipc_clwb(&slot->sequence);
        if (soa_seq != nullptr) {
            rbipc_clwb(soa_seq);
        }
        rbipc_clwb_fence();
    }
}

RBIPC_INLINE bool rbipc_audit_poison_slot(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot,
    RBIPC_ATOMIC(uint64_t) * soa_seq, uint64_t ticket, bool is_packed,
    bool unclaimed_only, RBIPC_ATOMIC(uint64_t) * recovery_counter) {
    bool poisoned =
        is_packed ? rbipc_slot_poison_packed_ex(slot, ticket, unclaimed_only)
                  : rbipc_slot_poison_ex(slot, ticket, unclaimed_only);
    if (!poisoned) {
        return false;
    }
    rbipc_audit_sync_soa_and_cxl(hdr, slot, soa_seq);
    atomic_fetch_add_explicit(&hdr->poisoned_slots_count, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(recovery_counter, 1, memory_order_relaxed);
    rbipc_thread_fence(memory_order_seq_cst);
    rbipc_sync_wake_all(&hdr->futex_seq, &hdr->futex_waiters);
    return true;
}

RBIPC_LEAF
bool rbipc_audit_recover_dead_producer_ex(rbipc_shm_header_t *hdr,
                                          rbipc_slot_t *slot, uint64_t ticket,
                                          RBIPC_ATOMIC(uint64_t) * soa_seq) {
    if (RBIPC_UNLIKELY(!hdr || !slot))
        return false;
    bool is_packed = (le32toh(hdr->flags) & RBIPC_FLAG_PACKED) != 0;
    uint64_t raw_seq =
        atomic_load_explicit(&slot->sequence, memory_order_acquire);
    uint64_t turn = is_packed ? rbipc_slot_unpack_seq(raw_seq) : raw_seq;
    uint64_t t_ticket =
        is_packed ? (ticket & RBIPC_PACKED_SEQ_TURN_MASK) : ticket;
    if (turn != t_ticket)
        return false;

    uint32_t state =
        is_packed ? rbipc_slot_unpack_state(raw_seq)
                  : atomic_load_explicit(&slot->state, memory_order_acquire);
    if (state == RBIPC_SLOT_EMPTY && is_packed) {
        state = atomic_load_explicit(&slot->state, memory_order_acquire);
    }
    if (state == RBIPC_SLOT_RESERVED || state == RBIPC_SLOT_RESERVING) {
        pid_t ppid = (pid_t)atomic_load_explicit(&slot->producer_pid,
                                                 memory_order_relaxed);
        if (ppid > 0 && !rbipc_audit_is_peer_alive(ppid)) {
            return rbipc_audit_poison_slot(hdr, slot, soa_seq, ticket,
                                           is_packed, false,
                                           &hdr->dead_producers_recovered);
        }
    }
    return false;
}

RBIPC_INLINE void rbipc_audit_recover_range(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slots,
    RBIPC_ATOMIC(uint64_t) * soa_seqs, uint64_t t, uint32_t count, uint32_t cap,
    bool is_packed,
    bool (*skip_pred)(uint64_t seq, uint64_t ticket, bool is_packed),
    bool (*recover)(rbipc_shm_header_t *hdr, rbipc_slot_t *slot,
                    uint64_t ticket, RBIPC_ATOMIC(uint64_t) * soa_seq)) {
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t ticket_i = t + (uint64_t)i;
        /* Zero-Trust: index with the validated cached capacity, never the
         * live shared hdr->capacity an attached peer may have inflated. */
        uint32_t idx = rbipc_hdr_slot_idx_cap(hdr, cap, ticket_i);
        rbipc_slot_t *slot_i = &slots[idx];
        uint64_t seq =
            atomic_load_explicit(&slot_i->sequence, memory_order_acquire);
        if (skip_pred(seq, ticket_i, is_packed)) {
            continue;
        }
        recover(hdr, slot_i, ticket_i, soa_seqs ? &soa_seqs[idx] : nullptr);
    }
}

RBIPC_LEAF
void rbipc_audit_recover_dead_producer_range_ex(rbipc_shm_header_t *hdr,
                                                rbipc_slot_t *slots,
                                                RBIPC_ATOMIC(uint64_t) *
                                                    soa_seqs,
                                                uint64_t t, uint32_t count,
                                                uint32_t cap) {
    if (RBIPC_UNLIKELY(!hdr || !slots))
        return;
    bool is_packed = (le32toh(hdr->flags) & RBIPC_FLAG_PACKED) != 0;
    rbipc_audit_recover_range(hdr, slots, soa_seqs, t, count, cap, is_packed,
                              rbipc_slot_is_ready_any,
                              rbipc_audit_recover_dead_producer_ex);
}

RBIPC_INLINE void rbipc_audit_wake_write_waiters(rbipc_shm_header_t *hdr,
                                                 RBIPC_ATOMIC(uint64_t) *
                                                     counter) {
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
    rbipc_thread_fence(memory_order_seq_cst);
    rbipc_sync_wake_all(&hdr->write_futex_seq, &hdr->write_waiters);
}

RBIPC_LEAF
bool rbipc_audit_recover_dead_consumer_ex(rbipc_shm_header_t *hdr,
                                          rbipc_slot_t *slot, uint64_t ticket,
                                          RBIPC_ATOMIC(uint64_t) * soa_seq) {
    if (RBIPC_UNLIKELY(!hdr || !slot))
        return false;
    bool is_packed = (le32toh(hdr->flags) & RBIPC_FLAG_PACKED) != 0;
    uint64_t lease_ns =
        atomic_load_explicit(&hdr->lease_timeout_ns, memory_order_relaxed);
    if (lease_ns > 0) {
        uint64_t now_ns = rbipc_clock_monotonic_ns();
        if (rbipc_slot_recover_expired_lease_ex(slot, &slot->sequence, ticket,
                                                lease_ns, now_ns, is_packed)) {
            rbipc_audit_sync_soa_and_cxl(hdr, slot, soa_seq);
            rbipc_audit_wake_write_waiters(hdr, &hdr->leases_revoked_count);
            return true;
        }
    }
    if (rbipc_slot_recover_dead_consumer_ex(slot, ticket, is_packed)) {
        rbipc_audit_sync_soa_and_cxl(hdr, slot, soa_seq);
        rbipc_audit_wake_write_waiters(hdr, &hdr->dead_consumers_recovered);
        return true;
    }
    return false;
}

RBIPC_LEAF
void rbipc_audit_recover_dead_consumer_range_ex(rbipc_shm_header_t *hdr,
                                                rbipc_slot_t *slots,
                                                RBIPC_ATOMIC(uint64_t) *
                                                    soa_seqs,
                                                uint64_t t, uint32_t count,
                                                uint32_t cap) {
    if (RBIPC_UNLIKELY(!hdr || !slots))
        return;
    bool is_packed = (le32toh(hdr->flags) & RBIPC_FLAG_PACKED) != 0;
    rbipc_audit_recover_range(hdr, slots, soa_seqs, t, count, cap, is_packed,
                              rbipc_slot_is_vacant_any,
                              rbipc_audit_recover_dead_consumer_ex);
}

RBIPC_LEAF
bool rbipc_audit_check_and_heal_ticket_hole_ex(rbipc_shm_header_t *hdr,
                                               rbipc_slot_t *slot,
                                               RBIPC_ATOMIC(uint64_t) * soa_seq,
                                               uint64_t ticket,
                                               rbipc_sync_state_t *sync_state) {
    if (RBIPC_UNLIKELY(!hdr || !slot || !sync_state))
        return false;

    bool is_packed = (le32toh(hdr->flags) & RBIPC_FLAG_PACKED) != 0;
    uint32_t state =
        is_packed ? rbipc_slot_unpack_state(atomic_load_explicit(
                        &slot->sequence, memory_order_acquire))
                  : atomic_load_explicit(&slot->state, memory_order_acquire);
    /* In untrusted packed mode, reserve_write marks slot->state = RESERVED
     * while leaving sequence low bits EMPTY until commit; check slot->state
     * so live packed producers are never misdiagnosed as ticket holes. */
    if (state == RBIPC_SLOT_EMPTY && is_packed) {
        state = atomic_load_explicit(&slot->state, memory_order_acquire);
    }
    if (state == RBIPC_SLOT_EMPTY) {
        uint64_t wt =
            atomic_load_explicit(&hdr->write_ticket, memory_order_acquire);
        if (rbipc_seq_diff(wt, ticket) > 0) {
            uint64_t now_ts = rbipc_clock_monotonic_ns();
            if (atomic_load_explicit(&hdr->active_producers,
                                     memory_order_acquire) == 0 ||
                (sync_state->hole_first_seen_ns != 0 &&
                 now_ts - sync_state->hole_first_seen_ns >=
                     RBIPC_TICKET_HOLE_GRACE_NS)) {
                return rbipc_audit_poison_slot(hdr, slot, soa_seq, ticket,
                                               is_packed, true,
                                               &hdr->ticket_holes_healed);
            } else if (sync_state->hole_first_seen_ns == 0) {
                sync_state->hole_first_seen_ns = now_ts;
            }
        }
    } else {
        sync_state->hole_first_seen_ns = 0;
    }
    return false;
}

RBIPC_LEAF
bool rbipc_audit_check_and_heal_ticket_hole(rbipc_shm_header_t *hdr,
                                            rbipc_slot_t *slot, uint64_t ticket,
                                            rbipc_sync_state_t *sync_state) {
    return rbipc_audit_check_and_heal_ticket_hole_ex(hdr, slot, nullptr, ticket,
                                                     sync_state);
}

RBIPC_LEAF
int rbipc_audit_revoke_expired_leases_ex(rbipc_shm_header_t *hdr,
                                         rbipc_slot_t *slots,
                                         RBIPC_ATOMIC(uint64_t) * soa_seqs,
                                         uint32_t cap, bool trusted_soa) {
    if (RBIPC_UNLIKELY(!hdr || !slots))
        return RBIPC_ERR_INVAL;

    uint64_t lease =
        atomic_load_explicit(&hdr->lease_timeout_ns, memory_order_relaxed);
    if (lease == 0)
        return 0;

    bool is_packed = (le32toh(hdr->flags) & RBIPC_FLAG_PACKED) != 0;
    uint64_t now = rbipc_clock_monotonic_ns();
    /* Zero-Trust: iterate and index only with the validated cached capacity;
     * never re-read the live shared hdr->capacity, which an attached peer can
     * inflate (CRC included) to drive out-of-bounds slot access. */
    int revoked_count = 0;

    for (uint32_t i = 0; i < cap; ++i) {
        rbipc_slot_t *slot = &slots[i];
        /* Acquire load pairs with mark_acquired's release store of
         * consumer_pid (M-m): seeing the new pid guarantees the timestamp
         * read below belongs to THIS turn, not the previous one. */
        uint32_t cpid =
            atomic_load_explicit(&slot->consumer_pid, memory_order_acquire);
        if (cpid > 0) {
            uint64_t acquired_ts = atomic_load_explicit(
                &slot->acquire_timestamp_ns, memory_order_relaxed);
            if (acquired_ts > 0 && now > acquired_ts &&
                (now - acquired_ts) >= lease) {
                /* Authority-correct sequence word (M-a): on trusted-SoA rings
                 * soa_seqs is the authoritative word (slot->sequence is an
                 * unmaintained mirror); everywhere else slot->sequence is
                 * authoritative and soa_seqs (when present) is the mirror. */
                RBIPC_ATOMIC(uint64_t) *seq_ptr =
                    trusted_soa ? &soa_seqs[i] : &slot->sequence;
                uint64_t seq =
                    atomic_load_explicit(seq_ptr, memory_order_acquire);
                uint64_t turn = is_packed ? rbipc_slot_unpack_seq(seq) : seq;
                uint64_t prev_ticket =
                    is_packed ? ((turn - 1ULL) & RBIPC_PACKED_SEQ_TURN_MASK)
                              : (turn - 1ULL);
                if (rbipc_hdr_slot_idx_cap(hdr, cap, prev_ticket) != i) {
                    continue;
                }
                uint64_t target_ticket = prev_ticket + (uint64_t)cap;
                if (rbipc_slot_recover_expired_lease_ex(
                        slot, seq_ptr, target_ticket, lease, now, is_packed)) {
                    if (trusted_soa) {
                        /* soa_seqs[i] IS the recovered word — flush it on CXL;
                         * never copy the unmaintained slot->sequence mirror
                         * back over the authoritative value. */
                        if (RBIPC_UNLIKELY(
                                (le32toh(hdr->flags) & RBIPC_FLAG_CXL) != 0U)) {
                            rbipc_clwb(seq_ptr);
                            rbipc_clwb_fence();
                        }
                    } else {
                        rbipc_audit_sync_soa_and_cxl(
                            hdr, slot, soa_seqs ? &soa_seqs[i] : nullptr);
                    }
                    revoked_count++;
                }
            }
        }
    }

    if (revoked_count > 0) {
        atomic_fetch_add_explicit(&hdr->leases_revoked_count,
                                  (uint64_t)revoked_count,
                                  memory_order_relaxed);
        rbipc_thread_fence(memory_order_seq_cst);
        rbipc_sync_wake_all(&hdr->write_futex_seq, &hdr->write_waiters);
    }
    return revoked_count;
}
