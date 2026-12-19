/**
 * @file rbipc_sync.h
 * @brief Zero-spin passive IPC synchronization engine based on Linux Fast
 * Userspace Mutexes.
 *
 * @details Implements thread-local deadline tracking and zero-spin futex
 * backoff. Completely eliminates active CPU busy-waiting loops, yielding
 * immediate thread suspension on kernel wait-queues and preserving zero-percent
 * CPU usage during idling or backpressure periods.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_SYNC_H
#define RBIPC_SYNC_H

#include "rbipc.h"
#include "rbipc_arch.h"
#include "rbipc_attr.h"

#include <stdint.h>

/**
 * @brief Default bounded CPU pause count for adaptive micro-spinning before
 * passive futex wait.
 */
#define RBIPC_SPIN_COUNT_DEFAULT 48U

/**
 * @brief Predicate callback signature evaluated during adaptive spin pauses.
 */
typedef bool (*rbipc_spin_pred_t)(void *arg);

/**
 * @brief Dynamic optimal spin pause count query from hardware profile.
 */
RBIPC_INLINE uint32_t rbipc_sync_spin_count(void) {
    return (uint32_t)rbipc_get_hardware_profile()->calibrated_spin_count;
}

/**
 * @brief Bounded CPU micro-pause execution helper.
 */
RBIPC_INLINE void rbipc_sync_spin_pause(uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        rbipc_cpu_pause();
    }
}

#define RBIPC_FUTEX_PERIOD_NS 20000000ULL
/* M-c/M-n design note: the 20 ms futex-wake quantum is a bounded-by-design
 * lost-wakeup recovery bound, not a latency guarantee. Waiters that miss an
 * edge (e.g. a peer on an older kernel without FUTEX_WAITV in a
 * mixed-capability mix, or the legacy FUTEX_WAIT fallback during shutdown)
 * re-scan the ring state at most one quantum later; no message can be lost,
 * only the wake is delayed by up to RBIPC_FUTEX_PERIOD_NS. */

/**
 * @def RBIPC_HW_WAIT_TIMEOUT_NS
 * @brief Default maximum duration in nanoseconds for hardware monitor wait
 * (UMWAIT C0.2 / WFET) under @ref RBIPC_WAIT_HW_MONITOR.
 */
#define RBIPC_HW_WAIT_TIMEOUT_NS 5000ULL

/**
 * @def RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS
 * @brief Shorter C0.1 hardware monitor wait window (2 us) used under
 * @ref RBIPC_WAIT_ADAPTIVE to curb p99.9 tail spikes at the UMWAIT-to-futex
 * transition on 10-20 us inter-message gaps.
 */
#define RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS 2000ULL

/**
 * @struct rbipc_sync_state_t
 * @brief Thread-local state tracking for backoff progression and deadline
 * timeout management.
 */
typedef struct {
    uint64_t deadline_ns; /**< Monotonic timestamp deadline in nanoseconds
                             (valid when @ref has_deadline is true). */
    bool has_deadline;    /**< Boolean flag indicating if an explicit operation
                             timeout deadline is active. */
    uint64_t hole_first_seen_ns; /**< Monotonic timestamp when an empty
                                    ticket-hole was first observed. */
} rbipc_sync_state_t;

/**
 * @brief Initialize a thread-local synchronization state object with an
 * optional timeout.
 *
 * @param[out] state      Pointer to synchronization state structure to
 * initialize.
 * @param[in]  timeout_ns Requested timeout in nanoseconds (0 for non-blocking,
 * UINT64_MAX for unbounded).
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_state_init(
    rbipc_sync_state_t *RBIPC_RESTRICT state, uint64_t timeout_ns);

/**
 * @brief Initialize process-level synchronization capabilities (e.g.
 * sys_membarrier registration).
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_init_process(void);

/**
 * @brief Execute an asymmetric memory barrier on the slow wait path (Linux
 * sys_membarrier).
 *
 * @details Shifts the sequential consistency ordering tax away from the
 * high-frequency producer/consumer commit and release fast paths onto this slow
 * kernel sleep path. Forces a hardware memory barrier across all active
 * execution cores/threads on the system.
 */
/**
 * @brief Query whether expedited asymmetric memory barriers (sys_membarrier)
 * are active in this process.
 */
RBIPC_INTERNAL RBIPC_LEAF bool rbipc_sync_has_asymmetric_barrier(void);

/**
 * @brief Fast-path fence before checking futex_waiters in Dekker pairing.
 * @details Emits a zero-cost compiler barrier when sys_membarrier expedited
 *          IPIs are active, and falls back to a full hardware seq_cst fence
 *          when sys_membarrier is unavailable (e.g. restricted seccomp).
 */
RBIPC_INLINE void rbipc_sync_fast_wake_fence(void) {
    if (RBIPC_LIKELY(rbipc_sync_has_asymmetric_barrier())) {
        atomic_signal_fence(memory_order_seq_cst);
    } else {
        rbipc_thread_fence(memory_order_seq_cst);
    }
}

RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_asymmetric_barrier(void);

/**
 * @brief Increment active waiter counter and execute asymmetric memory barrier.
 *
 * @param[in,out] futex_waiters Atomic counter in shared memory.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_register_waiter(
    RBIPC_ATOMIC(uint32_t) * futex_waiters);

/**
 * @brief Decrement active waiter counter using sequential consistency.
 *
 * @param[in,out] futex_waiters Atomic counter in shared memory.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_deregister_waiter(
    RBIPC_ATOMIC(uint32_t) * futex_waiters);

/**
 * @brief Execute a passive futex wait when a waiter is already registered.
 *
 * @details Evaluates deadline expiration. If time remains, waits on @p
 * futex_word. Unconditionally decrements @p futex_waiters upon returning or
 * timing out.
 *
 * @param[in,out] state         Thread-local synchronization state tracking
 * deadline.
 * @param[in]     futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in,out] futex_waiters Pointer to atomic waiter count in shared memory.
 *
 * @return 0 on continued wait / successful wake.
 * @retval RBIPC_ERR_TIMEOUT if deadline timestamp has been exceeded.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_sync_wait_registered(
    rbipc_sync_state_t *RBIPC_RESTRICT state,
    RBIPC_ATOMIC(uint32_t) * futex_word,
    RBIPC_ATOMIC(uint32_t) * futex_waiters);

/**
 * @brief Execute a passive futex wait when a waiter is already registered,
 * checking cooperative shutdown via vectorized sys_futex_waitv.
 *
 * @param[in,out] state         Thread-local synchronization state tracking
 * deadline.
 * @param[in]     futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in]     expected_val  Expected value of @p futex_word prior to wait.
 * @param[in,out] futex_waiters Pointer to atomic waiter count in shared memory.
 * @param[in]     shutdown_flag Pointer to cooperative shutdown flag (or NULL).
 *
 * @return 0 on continued wait / successful wake.
 * @retval RBIPC_ERR_TIMEOUT if deadline timestamp has been exceeded.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int
rbipc_sync_wait_registered_val_or_shutdown(
    rbipc_sync_state_t *RBIPC_RESTRICT state,
    RBIPC_ATOMIC(uint32_t) * futex_word, uint32_t expected_val,
    RBIPC_ATOMIC(uint32_t) * futex_waiters,
    const RBIPC_ATOMIC(uint32_t) * shutdown_flag);

RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int
rbipc_sync_wait_registered_or_shutdown(rbipc_sync_state_t *RBIPC_RESTRICT state,
                                       RBIPC_ATOMIC(uint32_t) * futex_word,
                                       RBIPC_ATOMIC(uint32_t) * futex_waiters,
                                       const RBIPC_ATOMIC(uint32_t) *
                                           shutdown_flag);

/**
 * @brief Execute a passive futex wait on direct slot sequence or proxy sequence
 * via sys_futex_waitv.
 *
 * @param[in,out] state         Thread-local synchronization state tracking
 * deadline.
 * @param[in]     slot_seq      Direct 64-bit slot sequence pointer.
 * @param[in]     expected_seq  Expected 64-bit sequence value.
 * @param[in]     proxy_seq     Shared proxy 32-bit futex sequence word.
 * @param[in,out] futex_waiters Pointer to atomic waiter count in shared memory.
 * @param[in]     shutdown_flag Pointer to cooperative shutdown flag (or NULL).
 *
 * @return 0 on continued wait / successful wake, RBIPC_ERR_TIMEOUT on
 * expiration.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_sync_wait_slot_registered(
    rbipc_sync_state_t *RBIPC_RESTRICT state,
    const RBIPC_ATOMIC(uint64_t) * slot_seq, uint64_t expected_seq,
    RBIPC_ATOMIC(uint32_t) * proxy_seq, RBIPC_ATOMIC(uint32_t) * futex_waiters,
    const RBIPC_ATOMIC(uint32_t) * shutdown_flag);

/**
 * @brief Execute a passive backoff step via Linux sys_futex suspension.
 *
 * @details Evaluates deadline expiration. If time remains, increments the
 * atomic @p futex_waiters counter, calls `SYS_futex` with `FUTEX_WAIT`, and
 * decrements @p futex_waiters upon waking.
 *
 * @param[in,out] state         Thread-local synchronization state tracking
 * deadline.
 * @param[in]     futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in]     futex_waiters Pointer to atomic waiter count in shared memory.
 *
 * @return 0 on continued wait / successful wake.
 * @retval RBIPC_ERR_TIMEOUT if deadline timestamp has been exceeded.
 */
RBIPC_NODISCARD RBIPC_INTERNAL RBIPC_LEAF int rbipc_sync_backoff(
    rbipc_sync_state_t *RBIPC_RESTRICT state,
    RBIPC_ATOMIC(uint32_t) * futex_word,
    RBIPC_ATOMIC(uint32_t) * futex_waiters);

/**
 * @brief Execute adaptive backoff with spin-then-wait policy.
 *
 * @param[in,out] state         Synchronization state tracking deadline.
 * @param[in]     futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in,out] futex_waiters Pointer to atomic waiter count in shared memory.
 * @param[in]     policy        Wait policy flags (@ref RBIPC_WAIT_ZERO_SPIN or
 * @ref RBIPC_WAIT_ADAPTIVE).
 * @param[in]     spin_budget   Number of spin pause iterations if adaptive
 * (e.g. @ref RBIPC_SPIN_COUNT_DEFAULT).
 * @param[in]     predicate     Optional predicate checking if wait condition
 * cleared.
 * @param[in]     arg           Context passed to @p predicate.
 *
 * @return 0 on success / condition met, @ref RBIPC_ERR_TIMEOUT on expiration,
 * or error code.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_sync_backoff_adaptive(
    rbipc_sync_state_t *RBIPC_RESTRICT state,
    RBIPC_ATOMIC(uint32_t) * futex_word, RBIPC_ATOMIC(uint32_t) * futex_waiters,
    uint32_t policy, uint32_t spin_budget, rbipc_spin_pred_t predicate,
    void *arg);

/**
 * @brief Execute a hardware-assisted monitor-wait (Tier 1: Intel WAITPKG /
 * ARM64 WFET).
 *
 * @param[in] monitored_addr Memory address to monitor for stores.
 * @param[in] timeout_ns     Maximum wait duration in nanoseconds (capped to
 * 5000 ns).
 * @param[in] predicate      Optional predicate callback to verify completion.
 * @param[in] arg            User argument passed to predicate.
 *
 * @return 0 on condition met, RBIPC_ERR_TIMEOUT on deadline, or -ENOSYS if
 * unsupported.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_sync_hardware_wait(
    const void *monitored_addr, uint64_t timeout_ns,
    rbipc_spin_pred_t predicate, void *arg);

/**
 * @brief Execute a hardware-assisted monitor-wait with explicit CPU power
 * substate.
 *
 * @param[in] monitored_addr Memory address to monitor for stores.
 * @param[in] timeout_ns     Maximum wait duration in nanoseconds (capped to
 * 5000 ns).
 * @param[in] predicate      Optional predicate callback to verify completion.
 * @param[in] arg            User argument passed to predicate.
 * @param[in] substate       Hardware power substate: 0 = C0.2 (deep power
 * saving), 1 = C0.1 (low latency).
 *
 * @return 0 on condition met, RBIPC_ERR_TIMEOUT on deadline, or -ENOSYS if
 * unsupported.
 */
RBIPC_NODISCARD RBIPC_INTERNAL int rbipc_sync_hardware_wait_substate(
    const void *monitored_addr, uint64_t timeout_ns,
    rbipc_spin_pred_t predicate, void *arg, uint32_t substate);

/**
 * @brief Wake up to @p count waiting threads on the specified futex word.
 *
 * @param[in] futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in] futex_waiters Pointer to atomic waiter count in shared memory.
 * @param[in] count         Maximum number of waiting threads to awaken.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_wake_n(
    RBIPC_ATOMIC(uint32_t) * futex_word, RBIPC_ATOMIC(uint32_t) * futex_waiters,
    uint32_t count);

/**
 * @brief Wake one waiting thread on the specified futex word after state
 * changes.
 *
 * @details Checks @p futex_waiters using atomic load with sequential
 * consistency. If 0 waiters are present, the expensive kernel syscall is
 * completely bypassed (0 context switches).
 *
 * @param[in] futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in] futex_waiters Pointer to atomic waiter count in shared memory.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_wake_one(RBIPC_ATOMIC(uint32_t) *
                                                       futex_word,
                                                   RBIPC_ATOMIC(uint32_t) *
                                                       futex_waiters);

/**
 * @brief Wake all waiting threads on the specified futex word (e.g. for
 * shutdown broadcast).
 *
 * @details Dispatches `FUTEX_WAKE` with `INT_MAX` if waiters are currently
 * sleeping.
 *
 * @param[in] futex_word    Pointer to atomic futex sequence word in shared
 * memory.
 * @param[in] futex_waiters Pointer to atomic waiter count in shared memory.
 */
RBIPC_INTERNAL RBIPC_LEAF void rbipc_sync_wake_all(RBIPC_ATOMIC(uint32_t) *
                                                       futex_word,
                                                   RBIPC_ATOMIC(uint32_t) *
                                                       futex_waiters);

#endif /* RBIPC_SYNC_H */
