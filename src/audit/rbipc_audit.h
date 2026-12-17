/**
 * @file rbipc_audit.h
 * @brief Peer liveness auditing, dead-peer crash recovery, ticket-hole healing,
 * and lease management.
 *
 * @details Implements Linux pidfd and POSIX signal process auditing to detect
 * crashed peers, executes atomic slot poisoning for terminated producers,
 * recovers slots abandoned by dead consumers, heals orphaned ticket allocations
 * (ticket-holes), and audits/revokes expired consumer leases.
 *
 * References:
 * - Christian Santarelli (2026), "librbipc: Lock-Free Shared-Memory Ring Buffer
 * IPC".
 * - Linux kernel pidfd_open(2) safe process recycling auditing.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_AUDIT_H
#define RBIPC_AUDIT_H

#include "rbipc.h"
#include "rbipc_attr.h"
#include "rbipc_sync.h"

#include <sys/types.h>

/**
 * @def RBIPC_TICKET_HOLE_GRACE_NS
 * @brief Default 50ms grace duration before an unpopulated EMPTY ticket-hole is
 * declared orphaned.
 */
#define RBIPC_TICKET_HOLE_GRACE_NS 50000000ULL

/**
 * @brief Audit whether a peer process with the specified PID is currently
 * alive.
 *
 * @details Probes process existence via Linux pidfd_open(2) and poll(2) with
 * fallback to kill(pid, 0).
 *
 * @param[in] pid Process identifier to audit.
 * @return true if process exists; false if confirmed terminated (ESRCH).
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_is_peer_alive(
    pid_t pid);

/**
 * @brief Inspect slot for dead producer crash and poison if producer
 * terminated.
 *
 * @param[in,out] hdr     Shared memory control header.
 * @param[in,out] slot    Slot descriptor to inspect.
 * @param[in]     ticket  Reserving ticket number.
 * @param[in,out] soa_seq Optional SoA sequence entry to synchronize (or NULL).
 *
 * @return true if slot was recovered and poisoned; false otherwise.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_recover_dead_producer_ex(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t ticket,
    RBIPC_ATOMIC(uint64_t) * soa_seq);

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_recover_dead_producer(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t ticket);

/**
 * @brief Recover a contiguous ticket range poisoned by dead producers.
 *
 * @details Zero-Trust invariant: slot/SoA indices are derived exclusively
 *          from the caller-supplied @p cap (the attach-time validated cached
 *          capacity). The live shared @c hdr->capacity is never re-read for
 *          array indexing because an attached peer can rewrite it.
 *
 * @param[in,out] hdr      Shared memory control header.
 * @param[in,out] slots    Slot array sized by @p cap.
 * @param[in,out] soa_seqs Optional SoA sequence array sized by @p cap (or
 * NULL).
 * @param[in]     t        First ticket of the range.
 * @param[in]     count    Number of tickets in the range.
 * @param[in]     cap      Validated slot capacity (cached_capacity).
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_audit_recover_dead_producer_range_ex(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slots,
    RBIPC_ATOMIC(uint64_t) * soa_seqs, uint64_t t, uint32_t count,
    uint32_t cap);

/**
 * @brief Inspect slot for dead consumer crash or expired lease and recycle
 * slot.
 *
 * @param[in,out] hdr     Shared memory control header.
 * @param[in,out] slot    Slot descriptor to inspect.
 * @param[in]     ticket  Target vacant ticket.
 * @param[in,out] soa_seq Optional SoA sequence entry to synchronize (or NULL).
 *
 * @return true if slot was recovered; false otherwise.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_recover_dead_consumer_ex(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t ticket,
    RBIPC_ATOMIC(uint64_t) * soa_seq);

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_recover_dead_consumer(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t ticket);

/**
 * @brief Recover a contiguous ticket range blocked by dead consumers or
 * expired leases.
 *
 * @details Zero-Trust invariant: slot/SoA indices are derived exclusively
 *          from the caller-supplied @p cap (the attach-time validated cached
 *          capacity). The live shared @c hdr->capacity is never re-read for
 *          array indexing because an attached peer can rewrite it.
 *
 * @param[in,out] hdr      Shared memory control header.
 * @param[in,out] slots    Slot array sized by @p cap.
 * @param[in,out] soa_seqs Optional SoA sequence array sized by @p cap (or
 * NULL).
 * @param[in]     t        First ticket of the range.
 * @param[in]     count    Number of tickets in the range.
 * @param[in]     cap      Validated slot capacity (cached_capacity).
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_audit_recover_dead_consumer_range_ex(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slots,
    RBIPC_ATOMIC(uint64_t) * soa_seqs, uint64_t t, uint32_t count,
    uint32_t cap);

/**
 * @brief Reclaim all slots whose consumer leases have expired.
 *
 * @details Zero-Trust invariant: the slot loop and index computations use
 *          exclusively the caller-supplied @p cap (the attach-time validated
 *          cached capacity). The live shared @c hdr->capacity is never
 *          re-read for array indexing because an attached peer can rewrite
 *          it (CRC included) to drive out-of-bounds slot writes.
 *
 * @param[in,out] hdr      Shared memory control header.
 * @param[in,out] slots    Slot array sized by @p cap.
 * @param[in,out] soa_seqs Optional SoA sequence array sized by @p cap (or
 * NULL).
 * @param[in]     cap      Validated slot capacity (cached_capacity).
 *
 * @return Number of expired leases revoked (>= 0), or negative error code.
 */
RBIPC_INTERNAL RBIPC_LEAF int rbipc_audit_revoke_expired_leases_ex(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slots,
    RBIPC_ATOMIC(uint64_t) * soa_seqs, uint32_t cap);

/**
 * @brief Detect and heal orphaned ticket allocations (ticket holes) where
 * producer crashed before reserving.
 *
 * @param[in,out] hdr        Shared memory control header.
 * @param[in,out] slot       Slot descriptor at the observed ticket.
 * @param[in,out] soa_seq    Optional SoA sequence entry to synchronize (or
 * NULL).
 * @param[in]     ticket     Observed ticket number.
 * @param[in,out] sync_state Thread-local synchronization state tracking
 * observation timestamp.
 *
 * @return true if ticket hole was diagnosed and healed via poisoning; false
 * otherwise.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_check_and_heal_ticket_hole_ex(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot,
    RBIPC_ATOMIC(uint64_t) * soa_seq, uint64_t ticket,
    rbipc_sync_state_t *sync_state);

RBIPC_INTERNAL RBIPC_LEAF bool rbipc_audit_check_and_heal_ticket_hole(
    rbipc_shm_header_t *hdr, rbipc_slot_t *slot, uint64_t ticket,
    rbipc_sync_state_t *sync_state);

#endif /* RBIPC_AUDIT_H */
