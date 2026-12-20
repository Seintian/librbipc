/**
 * @file rbipc.h
 * @brief librbipc: Lock-Free Shared-Memory Ring Buffer Inter-Process
 * Communication
 *
 * @details Implements a bounded, multi-producer multi-consumer (MPMC) lock-free
 * ring buffer architecture situated within POSIX shared memory, targeted at ISO
 * C23 and modern Linux kernels. * The library combines three core architectural
 * components:
 * 1. High-efficiency shared memory architecture: single 1x linear virtual
 * memory mapping for discrete slot queues with power-of-2 boundary masking,
 * with opt-in 2x virtual memory double-mapping (mirror windowing) for
 * continuous byte-stream boundary wrap-around.
 * 2. Cache-line isolated atomic sequence state machines (ticket-based
 * reservation) operating with memory order semantics that guarantee
 * single-turn, wait-free coordination on the fast path.
 * 3. Zero-spin passive synchronization utilizing Linux sys_futex primitives to
 * achieve immediate process suspension during contention or idle intervals,
 * ensuring 0% CPU consumption while maintaining sub-microsecond resumption
 * latency and automatic dead-peer crash recovery.
 *
 * References:
 * - Dmitry Vyukov (2010), "Bounded MPMC Queue", 1024cores.
 * - J. Wang, K. Zhang, X. Tang, B. Hua (IJPP 2013), "B-Queue: Efficient and
 * Practical Queuing for Fast Core-to-Core Communication".
 * - LMAX Disruptor (Thompson, Farley, Barker, Gee, Stewart, 2011), "Disruptor:
 * High performance alternative to bounded queues".
 * - Giacomoni, Moseley, Vachharajani (PPoPP 2008), "FastForward for efficient
 * pipeline parallelism: a cache-optimized concurrent lock-free queue".
 * - Ulrich Drepper (2007), "What Every Programmer Should Know About Memory",
 * Red Hat.
 * - Franke, Russell, Kirkwood (OLS 2002), "Fuss, Futexes and Furwocks: Fast
 * Userlevel Locking in Linux".
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_H
#define RBIPC_H

#include <sys/stat.h>
#include <sys/types.h>

/* ============================================================================
 * Layered Language-Standard Compatibility (public, namespace-clean)
 * ============================================================================
 *
 * The public headers only define reserved RBIPC_* macros: they never define
 * or redefine standard identifiers (nullptr, alignas, alignof, static_assert,
 * thread_local, atomic_*, memory_order), and never include <stdatomic.h> or
 * <assert.h>, so consumers may freely mix librbipc with their own <stdatomic.h>
 * (including GCC/Clang's C99 <stdatomic.h> extension) or polyfills. Internal
 * translation units obtain the standard-name polyfills from
 * src/platform/rbipc_cstd.h instead.
 *
 * Layers (always preferring the latest available):
 *   C++  : C++23 <stdatomic.h> _Atomic(T) -> C++11 std::atomic<T>
 *   C2y  : RBIPC_CSTD_C2Y (__STDC_VERSION__ > 202311L)
 *   C23  : RBIPC_CSTD_C23 (complete C23 core keywords; feature-based)
 *   C11  : RBIPC_CSTD_C11 (_Atomic, _Alignas, _Static_assert, _Thread_local)
 *   C99  : RBIPC_CSTD_C99 (GNU __attribute__ / __thread / __atomic_*)
 */
#ifdef __cplusplus
#include <cstddef>
#include <cstdint>
#define RBIPC_CSTD_C2Y 0
#define RBIPC_CSTD_C23 0
#define RBIPC_CSTD_C11 0
#define RBIPC_CSTD_C99 0
#if __cplusplus >= 202302L && defined(__has_include)
#if __has_include(<stdatomic.h>)
#include <stdatomic.h>
#endif
#endif
#if defined(__cpp_lib_stdatomic_h)
#define RBIPC_ATOMIC(T) _Atomic(T)
#else
#include <atomic>
#define RBIPC_ATOMIC(T) std::atomic<T>
#endif
#define RBIPC_ALIGNAS(x) alignas(x)
#define RBIPC_ALIGNOF(T) alignof(T)
#define RBIPC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#define RBIPC_THREAD_LOCAL thread_local
#define RBIPC_ZERO_INIT                                                        \
    {                                                                          \
    }
#define RBIPC_ENUM_TYPE(T) : T
#else
#include <stddef.h>
#include <stdint.h>

/**
 * @def RBIPC_CSTD_C2Y
 * @brief 1 when compiling as ISO C2y (working C26 draft, `-std=c2y`).
 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ > 202311L
#define RBIPC_CSTD_C2Y 1
#else
#define RBIPC_CSTD_C2Y 0
#endif

/**
 * @def RBIPC_CSTD_C23
 * @brief 1 when the complete ISO C23 core language used by librbipc is
 * available: `nullptr`, `bool`/`true`/`false`, `alignas`/`alignof`/
 * `static_assert`/`thread_local` keywords, empty `{}` initializers, fixed
 * underlying enum types (`enum : T`), and unnamed parameters.
 *
 * @details Feature-based rather than a bare `__STDC_VERSION__ >= 202000L`
 * threshold: GCC 9-12 and Clang 9-17 also report the provisional `202000L`
 * for `-std=c2x` while lacking most of those keywords (e.g. GCC 12 has no
 * `nullptr`/`alignas` keywords; Clang 17 rejects `enum : T` under
 * `-Wpedantic`). Final C23 (`202311L`, GCC 15+/Clang 18+) always qualifies;
 * provisional `-std=c2x` qualifies only on GCC >= 13, which implements the
 * whole set. Every other `-std=c2x` compiler falls back to the C11 layer while
 * still picking up individual C23 features (standard attributes,
 * `<stdbit.h>`, `<stdckdint.h>`) through `__has_c_attribute` /
 * `__has_include` feature tests.
 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#define RBIPC_CSTD_C23 1
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202000L &&              \
    defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13
#define RBIPC_CSTD_C23 1
#else
#define RBIPC_CSTD_C23 0
#endif

/**
 * @def RBIPC_CSTD_C11
 * @brief 1 when compiling as ISO C11 or later.
 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define RBIPC_CSTD_C11 1
#else
#define RBIPC_CSTD_C11 0
#endif

/**
 * @def RBIPC_CSTD_C99
 * @brief 1 when compiling as ISO C99 or later (minimum supported baseline).
 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#define RBIPC_CSTD_C99 1
#else
#error "librbipc requires at least an ISO C99 compiler"
#endif

/**
 * @def RBIPC_ATOMIC(T)
 * @brief Layered atomic type specifier: C11+ `_Atomic(T)` (a core keyword,
 * no `<stdatomic.h>` needed) unless the implementation defines
 * `__STDC_NO_ATOMICS__`; otherwise plain `T` accessed exclusively through
 * GCC/Clang `__atomic_*` memory-model builtins (identical size, alignment and
 * lock-free representation for the 32/64-bit fields used in shared memory).
 */
#if RBIPC_CSTD_C11 && !defined(__STDC_NO_ATOMICS__)
#define RBIPC_ATOMIC(T) _Atomic(T)
#else
#define RBIPC_ATOMIC(T) T
#endif

/* Layer 1 (C23 / C2y): core keywords. */
#if RBIPC_CSTD_C23
#define RBIPC_ALIGNAS(x) alignas(x)
#define RBIPC_ALIGNOF(T) alignof(T)
#define RBIPC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#define RBIPC_THREAD_LOCAL thread_local
#define RBIPC_ZERO_INIT                                                        \
    {                                                                          \
    }
#define RBIPC_ENUM_TYPE(T) : T
/* Layer 2 (C11 / C17 / provisional C2x): reserved-spelling keywords. */
#elif RBIPC_CSTD_C11
#include <stdbool.h>
#define RBIPC_ALIGNAS(x) _Alignas(x)
#define RBIPC_ALIGNOF(T) _Alignof(T)
#define RBIPC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#define RBIPC_THREAD_LOCAL _Thread_local
#define RBIPC_ZERO_INIT {0}
#define RBIPC_ENUM_TYPE(T)
/* Layer 3 (C99): GNU extensions. */
#else
#include <stdbool.h>
#if defined(__GNUC__) || defined(__clang__)
#define RBIPC_ALIGNAS(x) __attribute__((aligned(x)))
#define RBIPC_ALIGNOF(T) __alignof__(T)
#define RBIPC_STATIC_ASSERT(cond, msg) __extension__ _Static_assert(cond, msg)
#define RBIPC_THREAD_LOCAL __thread
#else
#error "librbipc C99 mode requires GCC or Clang (__attribute__, __atomic_*)"
#endif
#define RBIPC_ZERO_INIT {0}
#define RBIPC_ENUM_TYPE(T)
#endif
#endif

/**
 * @def RBIPC_HAS_C_ATTRIBUTE(attr)
 * @brief ISO C23 `__has_c_attribute` feature test, usable in any C mode.
 * @details Evaluates to non-zero only when compiling C in C2x/C23+ mode (so
 * `[[...]]` never triggers `-Wpedantic` "C23 extension" diagnostics in
 * C99/C11/C17) and the compiler reports support for @p attr.
 */
#if !defined(__cplusplus) && defined(__STDC_VERSION__) &&                      \
    __STDC_VERSION__ >= 202000L && defined(__has_c_attribute)
#define RBIPC_HAS_C_ATTRIBUTE(attr) __has_c_attribute(attr)
#else
#define RBIPC_HAS_C_ATTRIBUTE(attr) 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Compiler Directives, Attributes, and Optimization Annotations
 * ============================================================================
 */

/**
 * @def RBIPC_NODISCARD
 * @brief Directs the compiler to emit a warning or error if the function return
 * value is discarded. Layered: C23 / C++17 `[[nodiscard]]` (feature-tested via
 * `__has_c_attribute`, so provisional C2x compilers also use it) -> GNU
 * `__attribute__((warn_unused_result))` for C99/C11/C17 and C++11/14.
 */
#if (defined(__cplusplus) && __cplusplus >= 201703L) ||                        \
    RBIPC_HAS_C_ATTRIBUTE(nodiscard)
#define RBIPC_NODISCARD [[nodiscard]]
#elif defined(__GNUC__) || defined(__clang__)
#define RBIPC_NODISCARD __attribute__((warn_unused_result))
#else
#define RBIPC_NODISCARD
#endif

/**
 * @def RBIPC_MAYBE_UNUSED
 * @brief Layered unused-entity attribute: C23 / C++17 `[[maybe_unused]]` ->
 * GNU `__attribute__((unused))`.
 */
#if (defined(__cplusplus) && __cplusplus >= 201703L) ||                        \
    RBIPC_HAS_C_ATTRIBUTE(maybe_unused)
#define RBIPC_MAYBE_UNUSED [[maybe_unused]]
#elif defined(__GNUC__) || defined(__clang__)
#define RBIPC_MAYBE_UNUSED __attribute__((unused))
#else
#define RBIPC_MAYBE_UNUSED
#endif

/**
 * @def RBIPC_UNUSED_PARAM(type, name)
 * @brief Declares an intentionally unused function parameter: C23 / C++
 * unnamed parameter (N2510) -> @ref RBIPC_MAYBE_UNUSED named parameter.
 */
#if defined(__cplusplus) || RBIPC_CSTD_C23
#define RBIPC_UNUSED_PARAM(type, name) type
#else
#define RBIPC_UNUSED_PARAM(type, name) RBIPC_MAYBE_UNUSED type name
#endif

#if defined(__GNUC__) || defined(__clang__)
/**
 * @def RBIPC_API
 * @brief Public shared library symbol export attribute.
 */
#define RBIPC_API __attribute__((visibility("default")))

/**
 * @def RBIPC_RETURNS_NONNULL
 * @brief Asserts to the compiler that the function will never return a null
 * pointer.
 */
#define RBIPC_RETURNS_NONNULL __attribute__((returns_nonnull))

/**
 * @def RBIPC_PURE
 * @brief Designates a function whose return value depends solely on its
 * parameters and global memory.
 */
#define RBIPC_PURE __attribute__((pure))

/**
 * @def RBIPC_CONST
 * @brief Designates a pure mathematical function that examines only its
 * arguments and has no side effects.
 */
#define RBIPC_CONST __attribute__((const))

/**
 * @def RBIPC_HOT
 * @brief Instructs the compiler that the decorated function is on the execution
 * critical path.
 */
#define RBIPC_HOT __attribute__((hot))

/**
 * @def RBIPC_COLD
 * @brief Informs the compiler that the function is rarely executed (e.g. error
 * handling, shutdown).
 */
#define RBIPC_COLD __attribute__((cold))

/**
 * @def RBIPC_LEAF
 * @brief Asserts that the function does not call back into the caller's
 * translation unit.
 * @note Enables global register allocation across translation unit boundaries.
 */
#define RBIPC_LEAF __attribute__((leaf))

/**
 * @def RBIPC_LIKELY(x)
 * @brief Branch prediction hint indicating that the expression evaluates to
 * true with high probability.
 */
#define RBIPC_LIKELY(x) (__builtin_expect(!!(x), 1))

/**
 * @def RBIPC_UNLIKELY(x)
 * @brief Branch prediction hint indicating that the expression evaluates to
 * false with high probability.
 */
#define RBIPC_UNLIKELY(x) (__builtin_expect(!!(x), 0))

/**
 * @def RBIPC_ASSUME_ALIGNED(p, a)
 * @brief Asserts to the optimizer that pointer @p p is aligned to at least @p a
 * bytes.
 */
#define RBIPC_ASSUME_ALIGNED(p, a) __builtin_assume_aligned((p), (a))

/**
 * @def RBIPC_UNREACHABLE()
 * @brief Informs the compiler optimizer that execution cannot reach this point.
 * @details Layered: ISO C23 `<stddef.h>` `unreachable()` (N2826) -> GCC/Clang
 * `__builtin_unreachable()`.
 */
#if RBIPC_CSTD_C23 && defined(unreachable)
#define RBIPC_UNREACHABLE() unreachable()
#else
#define RBIPC_UNREACHABLE() __builtin_unreachable()
#endif

/**
 * @def RBIPC_RESTRICT
 * @brief C99/C11/C23 restrict keyword (or C++ __restrict__) indicating
 * disjoint, non-aliasing pointer access.
 */
#if defined(__cplusplus)
#define RBIPC_RESTRICT __restrict__
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#define RBIPC_RESTRICT restrict
#else
#define RBIPC_RESTRICT __restrict__
#endif
#else
#define RBIPC_API
#define RBIPC_RETURNS_NONNULL
#define RBIPC_PURE
#define RBIPC_CONST
#define RBIPC_HOT
#define RBIPC_COLD
#define RBIPC_LEAF
#define RBIPC_LIKELY(x) (x)
#define RBIPC_UNLIKELY(x) (x)
#define RBIPC_ASSUME_ALIGNED(p, a) (p)
#define RBIPC_UNREACHABLE() ((void)0)
#if defined(__cplusplus) && defined(_MSC_VER)
#define RBIPC_RESTRICT __restrict
#else
#define RBIPC_RESTRICT
#endif
#endif

/* ============================================================================
 * Constants & Error Codes
 * ============================================================================
 */

/**
 * @defgroup rbipc_errors Status & Error Codes
 * @brief Return codes emitted across the librbipc API surface.
 * @{
 */
#define RBIPC_OK 0 /**< Operation completed successfully without error. */
#define RBIPC_ERR_INVAL                                                        \
    (-1) /**< Invalid argument, null pointer, or illegal configuration         \
            parameter. */
#define RBIPC_ERR_NOMEM                                                        \
    (-2) /**< Memory allocation or virtual memory mapping subsystem failure.   \
          */
#define RBIPC_ERR_SYS                                                          \
    (-3) /**< Underlying Linux kernel system call failure; inspect errno for   \
            detail. */
#define RBIPC_ERR_FULL                                                         \
    (-4) /**< Ring buffer is currently full; no write slots available. */
#define RBIPC_ERR_EMPTY                                                        \
    (-5) /**< Ring buffer is currently empty; no committed read messages       \
            available. */
#define RBIPC_ERR_POISONED                                                     \
    (-6) /**< Reserving producer terminated prematurely; slot safely poisoned  \
            and bypassed. */
#define RBIPC_ERR_SHUTDOWN                                                     \
    (-7) /**< Ring buffer has signaled cooperative termination and was cleanly \
            drained. */
#define RBIPC_ERR_TIMEOUT                                                      \
    (-8) /**< Specified operation deadline expired prior to completion. */
#define RBIPC_ERR_BUSY                                                         \
    (-9) /**< Resource contention or uncommitted slot state encountered. */
#define RBIPC_ERR_OVERFLOW                                                     \
    (-10) /**< Geometric arithmetic or buffer size calculation exceeded        \
             addressable range. */
#define RBIPC_ERR_EXISTS (-11) /**< Shared memory object already exists. */
#define RBIPC_ERR_NOTSUP                                                       \
    (-12) /**< Operation not supported by underlying kernel or filesystem. */
/** @} */

/**
 * @defgroup rbipc_create_flags Creation Flags
 * @brief Flags controlling shared memory creation behavior.
 * @{
 */
#define RBIPC_CREATE_EXCL                                                      \
    0x0000U /**< Fail if shared memory object already exists (default safe     \
               mode). */
#define RBIPC_CREATE_OVERWRITE                                                 \
    0x0001U /**< Unlink and overwrite pre-existing shared memory object. */

/**
 * @def RBIPC_DEFAULT_SHM_MODE
 * @brief Default POSIX shared memory permissions (rw-rw----).
 */
#define RBIPC_DEFAULT_SHM_MODE (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP)

#define RBIPC_ROLE_PRODUCER                                                    \
    0x0002U /**< Process produces/writes messages to the ring buffer. */
#define RBIPC_ROLE_CONSUMER                                                    \
    0x0004U /**< Process consumes/reads messages from the ring buffer. */
#define RBIPC_ROLE_MONITOR                                                     \
    0x0008U /**< Process observes/monitors telemetry; does not increment       \
               active counters. */

/**
 * @defgroup rbipc_modes Architecture, Performance Tiers, and Execution Modes
 * Guide
 * @brief Comprehensive specification of librbipc execution modes, trust tiers,
 * memory backings, and their operational function pairings.
 *
 * @details
 * @section modes_overview 1. Architectural Philosophy & Mode Dimensions
 * librbipc provides an orthogonal multi-dimensional configuration model:
 *
 * 1. **Trust & Performance Tier**:
 *    - **Tier 1 (Zero-Trust Mode, Default, flag: 0)**:
 *      - *Core Concept*: Maximum process isolation, fault tolerance, and crash
 * forensics. Every slot transition is stamped with process identifiers (@c
 * pid_t) and monitored via monotonic lease timestamps. Dead peers are detected
 * using Linux @c pidfd_open(2) + @c poll(2) or @c kill(pid, 0).
 *      - *Workload Contexts*: Multi-tenant architectures, untrusted peer
 * processes, distributed microservices crossing security/privilege boundaries,
 * long-running daemons where peer crashes are expected.
 *      - *Paired Functions & Features*:
 *        - Bounded Consumer Leases: @ref rbipc_set_lease_timeout, @ref
 * rbipc_revoke_expired_leases
 *        - Crash Audit & Slot Healing: @ref
 * rbipc_audit_check_and_heal_ticket_hole, @ref rbipc_audit_is_peer_alive
 *        - Safe Reservation Rollback: @ref rbipc_abort_write
 *        - Forensic Inspection: @ref rbipc_get_slot_stats, CLI utility @c
 * bin/rbipc_stat
 *      - *Avoid When*: Latency budget is strictly sub-100 nanoseconds and all
 * peers operate within a shared trusted boundary.
 *
 *    - **Tier 2 (Trusted Mode, @ref RBIPC_FLAG_TRUSTED)**:
 *      - *Core Concept*: Pure Dmitriy Vyukov turn-based single sequence word
 * synchronization. Bypasses per-slot PID registration and state validation.
 * Fast path executes exactly 2 stores on write
 *        (@c slot->len + @c slot->sequence) and 1 store on read release (@c
 * slot->sequence).
 *      - *Workload Contexts*: Single-tenant architectures, cooperative
 * high-frequency trading (HFT) matching engines, intra-process thread rings,
 * tightly-coupled microservices within the same trust boundary, and low-latency
 * audio/video DSP pipelines where crash resilience is handled by an
 * orchestrator.
 *      - *Paired Functions & Features*:
 *        - Core Zero-Copy Single-Slot I/O: @ref rbipc_reserve_write, @ref
 * rbipc_commit_write,
 *          @ref rbipc_read_acquire, @ref rbipc_read_release
 *        - Wait Policies: @ref RBIPC_WAIT_ZERO_SPIN or @ref RBIPC_WAIT_ADAPTIVE
 * for dedicated pinned cores
 *        - Large Payloads (> 4,095 bytes up to 4 GiB): Dedicated 32-bit @c
 * slot->len field
 *        - Non-Temporal Cache-Bypassing Stores: @ref rbipc_write_stream, @ref
 * rbipc_stream_copy
 *      - *Avoid When*: Untrusted peers might crash while holding a slot,
 * leaving it indefinitely locked.
 *
 *    - **Tier 3 (Packed Descriptor Mode, @ref RBIPC_FLAG_PACKED)**:
 *      - *Core Concept*: 64-bit composite descriptor packing 48 bits of
 * monotonic sequence turn, 12 bits of payload length (0 to 4,095 bytes), and 4
 * bits of lifecycle state into a single atomic integer. Enables single-store
 * atomic publication and single-load tear-free multi-subscriber reads.
 *      - *Workload Contexts*: High-rate telemetry pipelines, IoT/sensor stream
 * aggregation, small RPC commands, financial market-data tick feeds, and 1-to-N
 * Multicast / PubSub.
 *      - *Paired Functions & Features*:
 *        - 1-to-N Multicast Publish-Subscribe: @ref rbipc_publish, @ref
 * rbipc_publish_batch,
 *          @ref rbipc_sub_poll, @ref rbipc_sub_poll_batch (guarantees
 * hardware-atomic tear-free reads)
 *        - B-Queue Vector Batching: @ref rbipc_reserve_write_batch, @ref
 * rbipc_commit_write_batch,
 *          @ref rbipc_read_acquire_batch, @ref rbipc_read_release_batch
 *        - SIMD Vector Sequence Scanning: Hardware-accelerated AVX2, AVX-512,
 * and ARM64 NEON scanners
 *      - *Avoid When*: Payloads exceed @ref RBIPC_PACKED_MAX_LEN (4,095 bytes).
 *
 *    - **Combined Tier 2+3 (Trusted & Packed Mode, @ref RBIPC_FLAG_TRUSTED |
 * @ref RBIPC_FLAG_PACKED)**:
 *      - *Core Concept*: Optimal configuration for low-latency small-message
 * communication (@f$ \le 4,095 @f$ bytes). Fuses trusted zero-metadata overhead
 * with 64-bit atomic composite descriptors. Exactly 1 store on commit, 1 store
 * on release, zero redundant metadata zeroing, and direct register unpacking.
 *      - *Workload Contexts*: High-frequency tick matching engines, low-latency
 * inter-thread actor queues, vector packet processing (VPP) pipelines requiring
 * maximum operations per second.
 *      - *Paired Functions & Features*:
 *        - B-Queue Vector Batching (Batch Sizes 16, 32, 64): Reaches **42.86
 * Mops/s** (5.88 GB/s transfer rate, 23.3 ns latency) in batch-32 and **17.85
 * Mops/s** in 1P-1C streaming on modern x86 cores.
 *        - CPU Core Pinning: @c pthread_setaffinity_np / @c sched_setaffinity
 *        - AVX2 Vectorized Sequence Scanning: Up to **514.70 Mslots/s** scan
 * throughput.
 *      - *Avoid When*: Payloads exceed 4,095 bytes or crash auditing is
 * required.
 *
 * 2. **Shared Memory Backing**:
 *    - **Anonymous Shared Memory (@ref RBIPC_SHM_ANON, Default)**: Fileless @c
 * memfd_create descriptor, sealed with @c F_ADD_SEALS, zero `/dev/shm`
 * footprint. Paired with @ref rbipc_send_fd and @ref rbipc_recv_fd_ex.
 *    - **Named POSIX Shared Memory (@ref RBIPC_SHM_NAMED)**: Global `/dev/shm`
 * filesystem rendezvous. Paired with @ref rbipc_create, @ref rbipc_attach, and
 * CLI monitoring via @c bin/rbipc_stat.
 *    - **HugeTLB & Dynamic 2MB Transparent HugePages (@ref
 * RBIPC_FLAG_HUGETLB)**: 2MB page alignment eliminating TLB miss stalls on
 * large rings (@f$ \ge 4\text{ MB} @f$ to 32MB+). Up to **4.51x speedup (+77.8%
 * latency reduction)**.
 *
 * 3. **Wait & Backoff Synchronization Policies**:
 *    - **Adaptive Hybrid (@ref RBIPC_WAIT_ADAPTIVE, Default)**: 48-iteration
 * micro-pause + 5 µs C0.1 hardware wait before kernel futex suspension. Paired
 * with general multi-threaded production workloads.
 *    - **Zero-Spin (@ref RBIPC_WAIT_ZERO_SPIN)**: Immediate passive futex
 * sleep. Paired with battery-powered devices, background jobs, and quiescent
 * services (0.13% - 0.3% idle CPU).
 *    - **Hardware Monitor-Wait (@ref RBIPC_WAIT_HW_MONITOR)**: Intel WAITPKG
 * (@c UMONITOR/@c UMWAIT) or ARM64 FEAT_WFxT (@c WFET). Paired with pinned
 * low-latency cores for user-space hardware monitor-wait without continuous CPU
 * busy-polling.
 * @{
 */

#define RBIPC_SHM_ANON                                                         \
    0x0010U /**< Explicitly select anonymous memfd shared memory. Default when \
               no choice is emitted. */
#define RBIPC_SHM_NAMED                                                        \
    0x0020U /**< Explicitly select named POSIX shared memory. */

#define RBIPC_FLAG_TRUSTED                                                     \
    0x0040U /**< Tier 2: Low-latency trusted mode (pure Vyukov sequence        \
               turns, bypasses PID tracking and state lag checks). */
#define RBIPC_FLAG_PACKED                                                      \
    0x0080U /**< Tier 3: 64-bit packed sequence/len/state descriptors for      \
               single-store atomic publication. Constrains slot payload length \
               to @ref RBIPC_PACKED_MAX_LEN (4,095 bytes). */
#define RBIPC_FLAG_HUGETLB                                                     \
    0x0100U /**< Request HugeTLB (2MB huge pages) backing shared memory.       \
               Reduces TLB misses and page table walking overhead for large    \
               buffers. Falls back cleanly if hugepages are unavailable on     \
               host. */
#define RBIPC_FLAG_WAIT_FREE                                                   \
    0x0200U /**< Nikolaev wCQ bounded wait-free helping mode (active since     \
               v3.1.0): every WRITE/READ turn on the ring announces itself in  \
               the 64-peer help table while it is pending, and any peer        \
               rendering cooperative assistance completes the turn of a        \
               producer/consumer preempted mid-operation, delivering the       \
               deterministic O(P) step bound that eliminates starvation and    \
               p99.999 tail spikes under OS preemption. Rings allocate the     \
               64-peer help table and attach fails with RBIPC_ERR_FULL when    \
               that table is exhausted. Caveats: helping assists               \
               mid-operation stalls — it cannot conjure ring space for a     \
               producer blocked on a FULL ring — and cross-process           \
               READ-release help is not renderable on leased rings (the lease  \
               CAS expects the poster's pid). */
#define RBIPC_FLAG_ISOLATED                                                    \
    0x0400U /**< Tier 1 Zero-Trust isolated mode with hardware Intel MPK / PKU \
               domain protection and Linux 6.10+ mseal(2) memory sealing.      \
               Fail-closed: if the platform cannot enforce isolation (CPU      \
               lacking PKU, musl without pkey support, key exhaustion, or      \
               pkey_mprotect failure), creation/attachment fails with          \
               @ref RBIPC_ERR_NOTSUP instead of silently downgrading the       \
               requested isolation to a no-op. */
#define RBIPC_FLAG_CXL                                                         \
    0x0800U /**< Compute Express Link (CXL) disaggregated fabric mode with     \
               cache-line writeback (CLWB) across PCIe Gen5/Gen6 fabrics. */
#define RBIPC_FLAG_SOA                                                         \
    0x1000U /**< ABI v2/v3 Data-Oriented Structure-of-Arrays contiguous        \
               8-byte sequence array for single-instruction SIMD batch         \
               scanning. */
#define RBIPC_FLAG_CACHE_REMAP                                                 \
    0x2000U /**< ABI v3 SCQ Cache_Remap bijective index permutation (Nikolaev, \
               DISC 2019) striding consecutive tickets across disjoint cache   \
               lines to eliminate multi-core MPMC SoA false sharing. */

#define RBIPC_HUGE_PAGE_2MB (2ULL * 1024 * 1024)

#define RBIPC_CREATE_ANON RBIPC_SHM_ANON
#define RBIPC_CREATE_NAMED RBIPC_SHM_NAMED
#define RBIPC_SHM_TYPE_ANONYMOUS RBIPC_SHM_ANON
#define RBIPC_SHM_TYPE_NAMED RBIPC_SHM_NAMED
#define RBIPC_MODE_TRUSTED RBIPC_FLAG_TRUSTED
#define RBIPC_MODE_PACKED RBIPC_FLAG_PACKED
#define RBIPC_CREATE_HUGETLB RBIPC_FLAG_HUGETLB
#define RBIPC_MODE_WAIT_FREE RBIPC_FLAG_WAIT_FREE
#define RBIPC_MODE_ISOLATED RBIPC_FLAG_ISOLATED
#define RBIPC_MODE_CXL RBIPC_FLAG_CXL
#define RBIPC_MODE_SOA RBIPC_FLAG_SOA
#define RBIPC_MODE_CACHE_REMAP RBIPC_FLAG_CACHE_REMAP
/** @} */

/**
 * @defgroup rbipc_packed_constants 64-Bit Packed Descriptor Bitfield Constants
 * @brief Bitmasks, bit shifts, and trade-off specifications for Tier 3 packed
 * descriptors.
 *
 * @details In Tier 3 Packed Mode (@ref RBIPC_FLAG_PACKED), the per-slot atomic
 * sequence counter, payload length, and lifecycle state flags are unified into
 * a single 64-bit atomic word (@c uint64_t):
 *
 *  - **Bits [63:16] (48 bits): Sequence Turn Counter.**
 *    Supports up to @f$ 2^{48} \approx 2.81 \times 10^{14} @f$ monotonic
 * sequence turns. At a sustained saturation rate of 10,000,000 messages/sec,
 * the 48-bit turn counter provides approximately 325 days of continuous
 * operation before wrapping around, guaranteeing robust ABA cycle protection.
 *
 *  - **Bits [15:4] (12 bits): Payload Length (0 to 4,095 bytes).**
 *    Caps individual slot payloads to @ref RBIPC_PACKED_MAX_LEN (4,095 bytes).
 *    This bit allocation directly reflects an architectural trade-off between
 *    maximum message size and runtime performance:
 *      - By dedicating 12 bits to length and 48 bits to sequence turns, the
 * slot descriptor can be published in a single 64-bit atomic store instruction
 *        (e.g., @c MOV on x86-64 or @c STLR on ARM64) with release semantics,
 *        completely eliminating the separate store to @c slot->len and cutting
 *        cache-line store traffic.
 *      - Furthermore, vector SIMD scanners (AVX-512, AVX2, AVX, SSE4.1, NEON)
 *        can inspect up to 8 slots per instruction by applying a single vector
 *        logical right shift (@c _mm256_srli_epi64 by 16) before equality
 * matching.
 *
 *  - **Bits [3:0] (4 bits): State Flags.**
 *    Encodes the slot lifecycle states (@ref RBIPC_SLOT_EMPTY,
 *    @ref RBIPC_SLOT_RESERVED, @ref RBIPC_SLOT_COMMITTED, @ref
 * RBIPC_SLOT_POISONED).
 *
 * @note **The "Terabytes per Second" Zero-Copy Trade-off:**
 *  - *Logical vs. Physical Bandwidth:* In benchmark results (e.g. @c
 * bench_suite.c Benchmark 5), librbipc achieves logical data transfer rates in
 * excess of
 *    **5.74 TB/s** (1 MiB payloads at 5.87M msgs/s) to **154.1 TB/s** (16 MiB
 * payloads at 9.86M msgs/s). This metric measures *virtual zero-copy
 * pointer-passing throughput*: because @c rbipc_reserve_write() and @c
 * rbipc_read_acquire() provide direct in-place access to shared memory buffers,
 * the CPU only transfers 64-bit slot sequence tickets across cache lines
 * without copying payload bytes.
 *  - *Physical DRAM Limit:* Physical host memory buses are physically bounded
 *    (dual-channel DDR4 at ~40–50 GB/s, dual-channel DDR5 at ~70–90 GB/s, and
 *    server 8-channel DDR5 at ~300–400 GB/s). Terabytes-per-second physical
 * throughput is physically impossible over host DRAM. If producer and consumer
 * applications physically touch, copy (@c memcpy), or stream all payload bytes,
 * throughput will saturate at the physical DDR bus bandwidth.
 *  - *Guidance:* For small, latency-critical messages (@f$ \le 4,095 @f$ bytes,
 *    such as financial ticks, RPC requests, sensor packets, audio samples), use
 *    **Tier 3 Packed Mode** (@ref RBIPC_FLAG_PACKED) for single-store atomic
 * publication. For large or streaming payloads (> 4,095 bytes up to 4 GiB), use
 * **Standard Mode** (Tier 1 or Tier 2 Trusted Mode @ref RBIPC_FLAG_TRUSTED),
 * which provides a dedicated 32-bit length field and supports multi-megabyte
 * zero-copy slot transfers.
 * @{
 */
#define RBIPC_PACKED_STATE_MASK 0x000000000000000FULL
#define RBIPC_PACKED_LEN_SHIFT 4U
#define RBIPC_PACKED_LEN_MASK 0x000000000000FFF0ULL
#define RBIPC_PACKED_SEQ_SHIFT 16U
#define RBIPC_PACKED_SEQ_MASK 0xFFFFFFFFFFFF0000ULL
/* 48-bit monotonic turn field recovered by shifting the packed seq word down by
 * RBIPC_PACKED_SEQ_SHIFT. Because the turn is stored in only 48 bits, any full
 * 64-bit ticket used for comparison must be masked with this constant in packed
 * mode; otherwise the ring deadlocks once tickets exceed 2^48. */
#define RBIPC_PACKED_SEQ_TURN_MASK 0x0000FFFFFFFFFFFFULL
#define RBIPC_PACKED_MAX_LEN 4095U
/** @} */
/** @} */

/**
 * @defgroup rbipc_wait_policies Wait & Backoff Synchronization Policies
 * @brief Policies controlling thread backoff synchronization behavior.
 * @{
 */
#define RBIPC_WAIT_ZERO_SPIN                                                   \
    0x0000U /**< Pure passive futex wait (zero CPU spin, lowest CPU usage). */
#define RBIPC_WAIT_ADAPTIVE                                                    \
    0x0001U /**< Two-phase adaptive spin-then-wait (bounded CPU pause before   \
               futex; default policy). */
#define RBIPC_WAIT_HW_MONITOR                                                  \
    0x0002U /**< Hardware-monitored sleep (WAITPKG UMWAIT C0.2 / ARM64 WFET)   \
               without active micro-spinning. */
/** @} */

/**
 * @defgroup rbipc_constants Structural & Operational Constants
 * @brief Architecture-specific, operational, and structural constants.
 * @{
 */
#define RBIPC_MAGIC                                                            \
    0x5242495043323032ULL /**< 64-bit structural header identifier             \
                           * ('RBIPC202').                                     \
                           */
#define RBIPC_VERSION                                                          \
    3U /**< Protocol layout format version number (ABI v3: 12-line header,     \
          dedicated Line 11 coordination/UINTR fields, SoA, and optional SCQ   \
          Cache_Remap). */
/**
 * @def RBIPC_CACHE_LINE
 * @brief Deterministic compile-time ABI cache-line geometry in bytes.
 *
 * @details Intentionally derived from stable target-architecture baselines (or
 * an explicit build-time `-DRBIPC_CACHE_LINE=<N>` override shared across all
 * communicating processes) rather than GCC's `__GCC_DESTRUCTIVE_SIZE` / C++17
 * `std::hardware_destructive_interference_size`. Those compiler-tuning macros
 * vary across `-mtune`/`-march` flags, compiler versions, and GCC vs. Clang
 * (e.g., 256 B vs. 64 B on AArch64), emit `-Winterference-size` warnings, and
 * would silently corrupt shared-memory ABI layouts (`rbipc_slot_t`,
 * `rbipc_shm_header_t`) across translation units or processes. Runtime hardware
 * cache-line probing (`sysconf(_SC_LEVEL1_DCACHE_LINESIZE)`) is exposed
 * separately through @ref rbipc_get_hardware_profile for non-ABI operations
 * such as `CLWB` flushing and streaming copies.
 */
#ifndef RBIPC_CACHE_LINE
#if defined(__s390x__) || defined(__a64fx__)
#define RBIPC_CACHE_LINE 256U
#elif defined(__powerpc__) || defined(__ppc64__) || defined(__PPC64__) ||      \
    (defined(__aarch64__) && (defined(__APPLE__) || defined(__THUNDERX__)))
#define RBIPC_CACHE_LINE 128U
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__) ||           \
    defined(__aarch64__) || defined(__riscv)
#define RBIPC_CACHE_LINE 64U
#elif defined(__arm__) || defined(__mips__)
#define RBIPC_CACHE_LINE 32U
#else
#define RBIPC_CACHE_LINE 64U
#endif
#endif
RBIPC_STATIC_ASSERT(RBIPC_CACHE_LINE >= 32U &&
                        (RBIPC_CACHE_LINE & (RBIPC_CACHE_LINE - 1U)) == 0U,
                    "RBIPC_CACHE_LINE must be a power of two >= 32 bytes");
#define RBIPC_MIN_CAPACITY                                                     \
    2U /**< Minimum allowable ring slot capacity (power-of-two). */
#define RBIPC_MAX_CAPACITY                                                     \
    (1U << 30U) /**< Maximum allowable ring slot capacity (2^30 slots,         \
                   satisfying RFC 1982 sequence distance). */
#define RBIPC_MAX_SLOT_SIZE                                                    \
    (UINT32_MAX - RBIPC_CACHE_LINE) /**< Maximum permissible slot payload size \
                                       before alignment overflow. */
#define RBIPC_SHM_MODE                                                         \
    (S_IRUSR | S_IWUSR | S_IRGRP |                                             \
     S_IWGRP) /**< Default POSIX shared memory permissions (0660: rw-rw----).  \
               */
#define RBIPC_ANON_MEMFD_NAME                                                  \
    "rbipc_anon" /**< Kernel descriptor name for anonymous memory files        \
                    created via memfd_create(). */
#define RBIPC_NSEC_PER_SEC                                                     \
    1000000000ULL /**< Number of nanoseconds per second. */
#define RBIPC_NSEC_PER_MSEC                                                    \
    1000000ULL /**< Number of nanoseconds per millisecond. */
/** @} */

/* ============================================================================
 * State Machine Constants
 * ============================================================================
 */

/**
 * @enum rbipc_slot_state
 * @brief Lifecycle progression states of a ring buffer slot descriptor.
 */
enum rbipc_slot_state RBIPC_ENUM_TYPE(uint32_t) {
    RBIPC_SLOT_EMPTY =
        0, /**< Slot is vacant and available for write ticket reservation. */
    RBIPC_SLOT_RESERVING = 1, /**< Slot is being reserved by producer;
                                 intermediate state for crash detection. In
                                 production this state is written only by the
                                 PubSub publisher path (blind in-progress mark;
                                 the seqlock sequence word is the sole
                                 arbiter), while the single-slot and batch
                                 fast paths CAS directly from EMPTY to
                                 RESERVED. */
    RBIPC_SLOT_RESERVED = 2,  /**< Slot is reserved by a producer; active
                                 in-place write payload population. */
    RBIPC_SLOT_COMMITTED = 3, /**< Slot payload write is committed; visible and
                                 available for reader consumption. */
    RBIPC_SLOT_POISONED = 4   /**< Reserving producer crashed or aborted write;
                                 slot poisoned to enable reader skip. */
};

/* ============================================================================
 * Shared Memory Data Structures
 * ============================================================================
 */

/**
 * @struct rbipc_slot_t
 * @brief Cache-line aligned slot control descriptor residing in shared memory.
 * @details Every slot descriptor manages a single message container within the
 * ring buffer. It is aligned to a 64-byte boundary to prevent false sharing
 * between concurrent worker cores.
 */
typedef struct {
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint64_t)
    sequence; /**< Monotonically increasing sequence
                 number for turn scheduling. */
    RBIPC_ATOMIC(uint32_t)
    state; /**< Slot lifecycle state, represented by @ref rbipc_slot_state. */
    RBIPC_ATOMIC(uint32_t)
    producer_pid; /**< Process ID of the reserving producer (for
               ESRCH crash detection). */
    RBIPC_ATOMIC(uint32_t)
    len; /**< Valid committed byte length of the written payload. */
    RBIPC_ATOMIC(uint32_t)
    consumer_pid; /**< Process ID of acquiring consumer (for
               crash recovery). */
    RBIPC_ATOMIC(uint64_t)
    acquire_timestamp_ns; /**< Monotonic timestamp in nanoseconds
                       when slot was acquired. */
#if RBIPC_CACHE_LINE > 32U
    uint8_t _pad[RBIPC_CACHE_LINE - 32U]; /**< Dynamic cache-line padding to
                                             prevent false sharing */
#endif
} rbipc_slot_t;

/* Enforce compile-time slot cache-line geometry and false-sharing immunity */
RBIPC_STATIC_ASSERT(sizeof(rbipc_slot_t) == RBIPC_CACHE_LINE,
                    "rbipc_slot_t size must match RBIPC_CACHE_LINE");
RBIPC_STATIC_ASSERT(
    RBIPC_ALIGNOF(rbipc_slot_t) == RBIPC_CACHE_LINE,
    "rbipc_slot_t must be aligned to RBIPC_CACHE_LINE boundary");

/**
 * @struct rbipc_shm_header_t
 * @brief Control header residing at byte offset 0 of the POSIX shared memory
 * file.
 * @details Encapsulates geometric dimensions, protocol versioning, and
 * cache-line isolated atomic synchronization counters for coordinating
 * producers and consumers.
 */
typedef struct {
    RBIPC_ATOMIC(uint64_t)
    magic; /**< Structural header identification signature (@ref RBIPC_MAGIC)
              published last with release semantics. */
    uint32_t version;        /**< Header protocol layout format version (@ref
                                  RBIPC_VERSION). */
    uint32_t flags;          /**< Operational mode and architecture flags (e.g.
                                RBIPC_FLAG_TRUSTED, RBIPC_FLAG_PACKED). */
    uint64_t total_shm_size; /**< Total file size in bytes of the shared memory
                                region. */
    uint64_t data_offset; /**< Page-aligned byte offset from base where payload
                             ring data begins. */
    uint64_t
        data_size; /**< Page-aligned byte size of the single circular buffer. */
    uint32_t capacity; /**< Total number of slot descriptors (strictly a power
                          of two). */
    uint32_t capacity_mask; /**< Fast bitwise indexing mask, precomputed as
                               (capacity - 1). */
    uint32_t slot_size;  /**< Maximum allowable payload byte capacity allocated
                            per slot. */
    uint32_t header_crc; /**< Hardware-accelerated CRC32C over immutable
                            configuration layout fields and compile-time
                            @ref RBIPC_CACHE_LINE ABI geometry. */

    /* Cache-line isolated hot atomic synchronization variables.
     * write_ticket and read_ticket are separated by 2 * RBIPC_CACHE_LINE (128 B
     * on x86-64/ARM64) to defeat adjacent-cache-line L2 spatial prefetcher
     * false sharing. */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint64_t)
    write_ticket; /**< Monotonic ticket counter claimed
                     by reserving producers. */
    uint8_t _pad_write_spatial[RBIPC_CACHE_LINE]; /**< Spatial prefetcher guard
                                                     line. */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint64_t)
    read_ticket; /**< Monotonic ticket counter claimed by
                  * acquiring consumers.
                  */
    uint8_t _pad_read_spatial[RBIPC_CACHE_LINE]; /**< Spatial prefetcher guard
                                                    line. */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint32_t)
    futex_seq; /**< Futex word sequence counter for consumer
                  wakeups (data ready). */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint32_t)
    futex_waiters; /**< Count of consumer threads actively sleeping on @c
                      futex_seq or slot sequence futexes. */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint32_t)
    write_futex_seq; /**< Futex word sequence counter for producer wakeups
                        (space ready). */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint32_t)
    write_waiters; /**< Count of producer threads actively sleeping on @c
                      write_futex_seq or slot sequence futexes. */

    /* Compacted cold/read-mostly lifecycle & configuration line (ABI v3,
     * Line 9 of the 12-line header): consolidates 5 rarely-mutated fields
     * onto a single cache line to reduce header L1d/TLB footprint. */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint32_t)
    shutdown_flag; /**< Atomic flag set to 1 when cooperative shutdown is
                      requested. */
    RBIPC_ATOMIC(uint32_t)
    active_producers; /**< Number of currently attached producer handles. */
    RBIPC_ATOMIC(uint32_t)
    active_consumers; /**< Number of currently attached consumer handles. */
    RBIPC_ATOMIC(uint32_t)
    eventfd_waiters; /**< Count of active eventfd/epoll
                        reactor waiters registered. */
    RBIPC_ATOMIC(uint64_t)
    lease_timeout_ns; /**< Configurable consumer lease duration in
                         nanoseconds (0 = disabled). */

    /* Cache-line isolated telemetry & operational error counters */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint64_t)
    poisoned_slots_count; /**< Cumulative count of slots poisoned (aborts /
                             dead peers / holes). */
    RBIPC_ATOMIC(uint64_t)
    dead_producers_recovered; /**< Cumulative count of dead
                           producer crash recoveries. */
    RBIPC_ATOMIC(uint64_t)
    dead_consumers_recovered; /**< Cumulative count of dead
                           consumer process recoveries. */
    RBIPC_ATOMIC(uint64_t)
    leases_revoked_count; /**< Cumulative count of expired
                       consumer leases revoked. */
    RBIPC_ATOMIC(uint64_t)
    ticket_holes_healed; /**< Cumulative count of orphaned ticket
                      holes healed. */

    /* ABI v3 dedicated coordination & user-interrupt notification line (Line
     * 11): eliminates bit-packing hacks on eventfd_waiters and help_slots[0]
     * and provides lock-free 64-peer Intel UINTR waiter signaling. */
    RBIPC_ALIGNAS(RBIPC_CACHE_LINE)
    RBIPC_ATOMIC(uint32_t)
    eventfd_signaled; /**< Dedicated NAPI-style edge-coalescing latch
                         (0 = armed, 1 = signaled). */
    RBIPC_ATOMIC(uint32_t)
    active_help_requests; /**< Dedicated wCQ active cooperative-help counter
                             for 1-load fast-path skip. */
    RBIPC_ATOMIC(uint64_t)
    uintr_waiter_mask; /**< 64-peer bitmask of threads awaiting Intel UINTR
                          SENDUIPI wakeups (0 = receiver awake, skip IPI). */
    RBIPC_ATOMIC(uint32_t)
    uintr_peer_count; /**< Number of armed UINTR waiter peers. Invariant:
                         count == popcount(uintr_waiter_mask); both fields
                         start at 0 at ring creation and every mask transition
                         goes through rbipc_uintr_set_waiter_bit /
                         rbipc_uintr_clear_waiter_bit, which maintain the
                         count via delta atomic fetch_add/fetch_sub updates
                         (never a torn popcount re-store). */
} rbipc_shm_header_t;

/* Enforce compile-time header alignment and cache-line separation for atomic
 * counters */
RBIPC_STATIC_ASSERT(
    RBIPC_ALIGNOF(rbipc_shm_header_t) == RBIPC_CACHE_LINE,
    "rbipc_shm_header_t must be aligned to RBIPC_CACHE_LINE boundary");
RBIPC_STATIC_ASSERT(
    sizeof(rbipc_shm_header_t) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t size must be a multiple of cache line size");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, write_ticket) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.write_ticket must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, read_ticket) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.read_ticket must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, read_ticket) -
            offsetof(rbipc_shm_header_t, write_ticket) >=
        (2UL * (size_t)RBIPC_CACHE_LINE),
    "write_ticket and read_ticket must be separated by >= 2 cache lines to "
    "prevent L2 spatial-prefetcher false sharing");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, futex_seq) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.futex_seq must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, futex_waiters) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.futex_waiters must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, write_futex_seq) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.write_futex_seq must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, write_waiters) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.write_waiters must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, shutdown_flag) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.shutdown_flag must reside on an isolated cache line");
RBIPC_STATIC_ASSERT(
    offsetof(rbipc_shm_header_t, eventfd_signaled) % RBIPC_CACHE_LINE == 0,
    "rbipc_shm_header_t.eventfd_signaled must reside on an isolated cache "
    "line");

/**
 * @struct rbipc_hardware_profile_t
 * @brief Dynamic hardware topology, page geometry, and microarchitectural
 * parameters.
 */
typedef struct {
    size_t cache_line_size;  /**< Physical L1 data cache line size in bytes. */
    size_t destructive_size; /**< False-sharing avoidance alignment boundary in
                                bytes. */
    size_t page_size;        /**< Base virtual memory page size in bytes. */
    size_t huge_page_size;   /**< System default HugeTLB page size in bytes. */
    size_t l2_cache_size;    /**< L2 cache size in bytes. */
    size_t l3_cache_size;    /**< Shared L3/LLC cache size in bytes. */
    size_t stream_threshold; /**< Optimal non-temporal streaming cutoff in
                                bytes. */
    size_t dma_offload_threshold;   /**< Optimal Intel DSA offload cutoff in
                                       bytes. */
    uint32_t calibrated_spin_count; /**< Calibrated base CPU pause iteration
                                       count. */
    uint64_t
        tsc_ticks_per_ns;  /**< Calibrated or hardware crystal TSC ticks/ns. */
    uint32_t online_cores; /**< Number of active online CPU cores. */
} rbipc_hardware_profile_t;

/**
 * @brief Retrieve process-cached hardware profile. Zero overhead on subsequent
 * calls.
 *
 * @details The profile is calibrated exactly once on the first call
 * (one-shot initialization guarded by an atomic state word). A thread killed
 * while holding the initialization guard is a theoretical liveness hazard:
 * concurrent first-callers spin on the guard until it completes — the guard
 * is never retried or taken over.
 *
 * @return Immutable pointer to cached hardware profile.
 */
RBIPC_NODISCARD RBIPC_API const rbipc_hardware_profile_t *
rbipc_get_hardware_profile(void);

/**
 * @struct rbipc_stats_t
 * @brief Point-in-time telemetry snapshot of ring buffer state and operational
 * counters.
 */
typedef struct {
    uint64_t total_shm_size; /**< Total size in bytes of the underlying shared
                                memory file. */
    uint64_t data_size; /**< Byte size of the single circular payload buffer. */
    uint32_t capacity;  /**< Total slot capacity of the ring buffer. */
    uint32_t slot_size; /**< Maximum payload capacity in bytes per slot. */
    uint64_t write_ticket; /**< Next ticket number to be claimed by writing
                              producers. */
    uint64_t read_ticket;  /**< Next ticket number to be claimed by acquiring
                              consumers. */
    uint32_t active_producers; /**< Total count of attached active producer
                                  processes. */
    uint32_t active_consumers; /**< Total count of attached active consumer
                                  processes. */
    uint32_t futex_waiters;    /**< Count of consumer threads currently
                                  suspended waiting for data (futex_seq). */
    uint32_t write_waiters;    /**< Count of producer threads currently
                                  suspended waiting for space (write_futex_seq). */
    uint32_t eventfd_waiters;  /**< Count of registered eventfd/epoll reactor
                                  waiters. */
    uint64_t lease_timeout_ns; /**< Configured consumer holding lease duration
                                  in nanoseconds. */
    uint64_t backlog; /**< Instantaneous unconsumed message count clamped to [0,
                         capacity]. */
    uint64_t poisoned_slots_count;     /**< Cumulative count of slots marked
                                          POISONED (aborts / dead peers / holes). */
    uint64_t dead_producers_recovered; /**< Cumulative count of dead producer
                                          crash recoveries. */
    uint64_t dead_consumers_recovered; /**< Cumulative count of dead consumer
                                          process recoveries. */
    uint64_t leases_revoked_count;     /**< Cumulative count of expired consumer
                                          leases revoked. */
    uint64_t ticket_holes_healed; /**< Cumulative count of orphaned ticket holes
                                     healed. */
    bool is_shutdown; /**< Boolean indicator confirming if ring shutdown has
                         been signaled. */
} rbipc_stats_t;

/**
 * @struct rbipc_slot_stats_t
 * @brief Point-in-time instantaneous histogram of slot states across the ring.
 */
typedef struct {
    uint32_t capacity;    /**< Total capacity of the slot table. */
    uint32_t empty_count; /**< Number of slots currently in EMPTY state. */
    uint32_t
        reserving_count; /**< Number of slots currently in RESERVING state. */
    uint32_t reserved_count;  /**< Number of slots currently in RESERVED state
                                 (being populated). */
    uint32_t committed_count; /**< Number of slots currently in COMMITTED state
                                 (ready to read). */
    uint32_t
        poisoned_count; /**< Number of slots currently in POISONED state. */
    uint32_t active_leased_slots;  /**< Number of slots currently held under
                                      consumer lease. */
    uint64_t max_lease_elapsed_ns; /**< Maximum elapsed holding duration in ns
                                      among currently leased slots. */
} rbipc_slot_stats_t;

/**
 * @struct rbipc_iovec_t
 * @brief Vector descriptor for B-Queue batch write reservations.
 */
typedef struct {
    void *
        buf; /**< Direct pointer to reserved payload buffer in shared memory. */
    uint64_t ticket;  /**< Monotonic 64-bit ticket identifier assigned to this
                         slot reservation. */
    uint32_t max_len; /**< Maximum allowable payload length in bytes for this
                         slot. */
} rbipc_iovec_t;

/**
 * @struct rbipc_rovec_t
 * @brief Vector descriptor for B-Queue batch read acquisitions.
 *
 * @details In untrusted mode a slot that was poisoned (its producer crashed
 * before committing) yields a descriptor with @c buf == NULL and @c len == 0.
 * The caller MUST still release such slots (they are part of the claimed
 * contiguous ticket run) via @ref rbipc_read_release_batch, but MUST NOT
 * dereference @c buf. Callers that cannot tolerate poisoned slots should use
 * the single-message @ref rbipc_read family, which reports
 * @ref RBIPC_ERR_POISONED explicitly.
 */
typedef struct {
    const void *buf; /**< Direct read-only pointer to payload data in shared
                        memory, or NULL if the slot was poisoned (untrusted
                        mode). May be NULL only for poisoned slots; callers must
                        treat @c buf == NULL as "skip this slot". */
    uint64_t ticket; /**< Monotonic 64-bit ticket identifier assigned to this
                        acquired slot. */
    uint32_t len;    /**< Exact byte length of the committed message payload (0
                        for poisoned slots). */
} rbipc_rovec_t;

/* ============================================================================
 * Opaque Local Handle
 * ============================================================================
 */

/**
 * @typedef rbipc_ring_t
 * @brief Opaque process-local handle referencing an attached ring buffer
 * instance.
 */
typedef struct rbipc_ring rbipc_ring_t;

/* ============================================================================
 * Public API Surface
 * ============================================================================
 */

/**
 * @brief Creates a new shared memory IPC ring buffer with creation flags and
 * permissions.
 *
 * @details Allocates a POSIX shared memory object or an anonymous memfd,
 * truncates it to the precomputed geometric size (control header, cache-aligned
 * slot table, and page-aligned payload buffer), configures Linux file seals
 * (F_SEAL_SHRINK | F_SEAL_GROW), initializes slot sequence state machines, and
 * establishes the shared memory virtual address region.
 *
 * @param[in]  name      POSIX shared memory object name (e.g. "/my_ring"),
 * or NULL to use the default anonymous shared memory. A non-NULL name must be
 * a valid POSIX shared-memory name (initial '/', at least one following
 * character, no further slashes, <= NAME_MAX); an empty string is NOT
 * anonymous and fails with @ref RBIPC_ERR_INVAL.
 * @param[in]  capacity  Requested slot count (automatically rounded up to the
 * next power of two, >= @ref RBIPC_MIN_CAPACITY).
 * @param[in]  slot_size Requested payload size per slot in bytes.
 * @param[in]  flags     Creation flags (@ref RBIPC_CREATE_EXCL or @ref
 * RBIPC_CREATE_OVERWRITE) combined with optional role flags (@ref
 * RBIPC_ROLE_PRODUCER), optional memory backing flags (@ref RBIPC_SHM_ANON
 * or @ref RBIPC_SHM_NAMED; anonymous is default), and performance mode flags:
 *   - @c 0 (Tier 1 Zero-Trust, Default): Full process isolation, PID stamping,
 *     lease timeout auditing, and dead-peer crash recovery.
 *   - @ref RBIPC_FLAG_TRUSTED (Tier 2): Pure Vyukov sequence synchronization,
 *     bypassing per-slot PID registration and consumer state checks. Ideal for
 *     trusted processes and sub-100ns latency.
 *   - @ref RBIPC_FLAG_PACKED (Tier 3): 64-bit packed sequence/length/state
 *     descriptors for single-store atomic publication and tear-free multicast.
 *     Payload length constrained to @f$ \le @ref RBIPC_PACKED_MAX_LEN @f$
 * (4,095 B).
 *   - @c RBIPC_FLAG_TRUSTED | @c RBIPC_FLAG_PACKED (Combined Tier 2+3): Peak
 *     throughput small-message mode (1 store on commit, 1 on release).
 *   - @ref RBIPC_FLAG_HUGETLB (HugeTLB / THP): Request 2MB HugeTLB / Dynamic
 * THP backing. For an exhaustive contextual selection guide, see @ref
 * rbipc_modes.
 * @param[in]  mode      POSIX file permission mode bits (e.g. 0660; enforced
 * via fchmod).
 * @param[out] out_ring  Location to store pointer to the allocated ring buffer
 * handle.
 *
 * @return @ref RBIPC_OK on successful initialization.
 * @retval RBIPC_ERR_EXISTS if object exists and @ref RBIPC_CREATE_OVERWRITE was
 * not specified.
 * @retval RBIPC_ERR_INVAL  if parameters or flags are invalid, if
 * @ref RBIPC_FLAG_PACKED is set with @p slot_size > @ref RBIPC_PACKED_MAX_LEN,
 * or if a non-NULL @p name is not a valid POSIX shared-memory name.
 * @retval RBIPC_ERR_NOMEM  if virtual memory allocation or mmap fails.
 * @retval RBIPC_ERR_SYS    if an underlying kernel syscall fails.
 * @retval RBIPC_ERR_NOTSUP if RBIPC_FLAG_ISOLATED is requested but the kernel
 * cannot provide a protection key (fail-closed: isolation is never silently
 * downgraded).
 *
 * @see rbipc_modes
 * @see rbipc_create
 * @see rbipc_create_anon
 * @see rbipc_destroy
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_create_ex(
    const char *RBIPC_RESTRICT name, size_t capacity, uint32_t slot_size,
    uint32_t flags, mode_t mode, rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Create a new shared-memory IPC ring buffer.
 *
 * @details If @p name is NULL or empty, creates an anonymous memory ring buffer
 * via memfd_create() (the default choice). If @p name is a valid POSIX shared
 * memory name (e.g. "/my_ring"), creates a named POSIX shared memory object.
 *
 * @param[in]  name      POSIX shared memory object name (e.g. "/my_ring"), or
 * NULL to create the default anonymous memory ring buffer. A non-NULL name
 * must be a valid POSIX shared-memory name (initial '/', at least one
 * following character, no further slashes); an empty string is NOT anonymous
 * and fails with @ref RBIPC_ERR_INVAL.
 * @param[in]  capacity  Requested slot count (automatically rounded up to next
 * power of two).
 * @param[in]  slot_size Requested payload size per slot in bytes.
 * @param[out] out_ring  Location to store pointer to the allocated ring buffer
 * handle.
 *
 * @return @ref RBIPC_OK on successful initialization.
 * @retval RBIPC_ERR_EXISTS if named object exists.
 * @retval RBIPC_ERR_INVAL  if parameters are invalid or a non-NULL @p name is
 * not a valid POSIX shared-memory name.
 * @retval RBIPC_ERR_NOMEM  if virtual memory allocation or mmap fails.
 * @retval RBIPC_ERR_SYS    if an underlying kernel syscall fails.
 * @retval RBIPC_ERR_NOTSUP if RBIPC_FLAG_ISOLATED is requested but the kernel
 * cannot provide a protection key (fail-closed: isolation is never silently
 * downgraded).
 *
 * @see rbipc_create_ex
 * @see rbipc_create_anon
 * @see rbipc_destroy
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_create(
    const char *RBIPC_RESTRICT name, size_t capacity, uint32_t slot_size,
    rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Create a new anonymous shared-memory IPC ring buffer.
 *
 * @details Creates an anonymous memory ring buffer via memfd_create()
 * (default). Does not expose any path in /dev/shm.
 *
 * @param[in]  capacity  Requested slot count (automatically rounded up to next
 * power of two).
 * @param[in]  slot_size Requested payload size per slot in bytes.
 * @param[out] out_ring  Location to store pointer to the allocated ring buffer
 * handle.
 *
 * @return @ref RBIPC_OK on successful initialization.
 * @retval RBIPC_ERR_INVAL  if parameters are invalid.
 * @retval RBIPC_ERR_NOMEM  if virtual memory allocation or mmap fails.
 * @retval RBIPC_ERR_SYS    if an underlying kernel syscall fails.
 * @retval RBIPC_ERR_NOTSUP if RBIPC_FLAG_ISOLATED is requested but the kernel
 * cannot provide a protection key (fail-closed: isolation is never silently
 * downgraded).
 *
 * @see rbipc_create
 * @see rbipc_create_ex
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_create_anon(
    size_t capacity, uint32_t slot_size,
    rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Attach to an existing named shared-memory IPC ring buffer with
 * participant role flags.
 *
 * @param[in]  name       POSIX shared memory object name (e.g. "/my_ring").
 * @param[in]  role_flags Role flags (@ref RBIPC_ROLE_PRODUCER, @ref
 * RBIPC_ROLE_CONSUMER, or @ref RBIPC_ROLE_MONITOR).
 * @param[out] out_ring   Location to store the pointer to the allocated ring
 * handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p name or @p out_ring is NULL or @p role_flags is
 * invalid.
 * @retval RBIPC_ERR_NOMEM if virtual address space mapping fails.
 * @retval RBIPC_ERR_FULL  if the ring is WAIT_FREE and its cooperative helper
 * table (RBIPC_HELP_MAX_PEERS, 64 peers) is already full.
 * @retval RBIPC_ERR_SYS   if shm_open or fstat fails.
 * @retval RBIPC_ERR_NOTSUP if the ring was created with RBIPC_FLAG_ISOLATED
 * and the kernel cannot provide a protection key (fail-closed).
 *
 * @see rbipc_attach
 * @see rbipc_create
 * @see rbipc_detach
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_attach_ex(
    const char *RBIPC_RESTRICT name, uint32_t role_flags,
    rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Attach to an existing named shared-memory IPC ring buffer as standard
 * consumer.
 *
 * @details Opens an existing POSIX shared memory object by name, probes and
 * verifies the structural integrity of the control header (@ref RBIPC_MAGIC,
 * version, power-of-two capacity), maps the metadata and shared data regions
 * into the caller's virtual address space, and increments the active attachee
 * counter with default consumer role.
 *
 * @param[in]  name     POSIX shared memory object name (e.g. "/my_ring").
 *                      Must begin with an initial slash and contain no
 * subsequent slashes (POSIX shm_open(3)).
 * @param[out] out_ring Location to store the pointer to the allocated ring
 * handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p name or @p out_ring is NULL or invalid.
 * @retval RBIPC_ERR_NOMEM if virtual address space mapping fails.
 * @retval RBIPC_ERR_FULL  if the ring is WAIT_FREE and its cooperative helper
 * table (RBIPC_HELP_MAX_PEERS, 64 peers) is already full.
 * @retval RBIPC_ERR_SYS   if shm_open or fstat fails (e.g. ENOENT if ring does
 * not exist).
 * @retval RBIPC_ERR_NOTSUP if the ring was created with RBIPC_FLAG_ISOLATED
 * and the kernel cannot provide a protection key (fail-closed).
 *
 * @see rbipc_attach_ex
 * @see rbipc_create
 * @see rbipc_attach_fd
 * @see rbipc_detach
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_attach(
    const char *RBIPC_RESTRICT name, rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Attach to an existing shared-memory IPC ring buffer via open fd with
 * participant role flags.
 *
 * @param[in]  fd         Open shared memory file descriptor.
 * @param[in]  role_flags Role flags (@ref RBIPC_ROLE_PRODUCER, @ref
 * RBIPC_ROLE_CONSUMER, or @ref RBIPC_ROLE_MONITOR).
 * @param[out] out_ring   Location to store the pointer to the allocated ring
 * handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p fd or @p out_ring is invalid, @p role_flags
 * is invalid, or the object fails header/layout validation — including the
 * post-map size re-check rejecting an object truncated below the layout size
 * by a concurrent peer ftruncate(2).
 * @retval RBIPC_ERR_NOMEM if virtual memory allocation or mmap fails.
 * @retval RBIPC_ERR_FULL  if the ring is WAIT_FREE and its cooperative helper
 * table (RBIPC_HELP_MAX_PEERS, 64 peers) is already full.
 * @retval RBIPC_ERR_SYS   if system calls fail.
 * @retval RBIPC_ERR_NOTSUP if the ring was created with RBIPC_FLAG_ISOLATED
 * and the kernel cannot provide a protection key (fail-closed).
 *
 * @see rbipc_attach_fd
 * @see rbipc_attach
 * @see rbipc_get_fd
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_attach_fd_ex(
    int fd, uint32_t role_flags, rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Attach to an existing shared-memory IPC ring buffer via open file
 * descriptor.
 *
 * @details Enables anonymous IPC across process boundaries where file
 * descriptors are inherited via fork() or received across UNIX domain sockets
 * via SCM_RIGHTS ancillary data. Validates header geometry and establishes
 * shared memory virtual addresses as standard consumer.
 *
 * @param[in]  fd       Open, readable and writable file descriptor referencing
 * the shared memory object.
 * @param[out] out_ring Location to store the pointer to the allocated ring
 * handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p fd is invalid or @p out_ring is NULL.
 * @retval RBIPC_ERR_NOMEM if memory mapping fails.
 * @retval RBIPC_ERR_FULL  if the ring is WAIT_FREE and its cooperative helper
 * table (RBIPC_HELP_MAX_PEERS, 64 peers) is already full.
 * @retval RBIPC_ERR_SYS   if descriptor validation or memory mapping fails.
 * @retval RBIPC_ERR_NOTSUP if the ring was created with RBIPC_FLAG_ISOLATED
 * and the kernel cannot provide a protection key (fail-closed).
 *
 * @see rbipc_attach_fd_ex
 * @see rbipc_attach
 * @see rbipc_get_fd
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_attach_fd(
    int fd, rbipc_ring_t **RBIPC_RESTRICT out_ring);

/**
 * @brief Detach from the ring buffer, unmapping virtual memory regions and
 * closing handles.
 *
 * @details Decrements active attachee counters in the control header, unmaps
 * metadata and shared circular memory windows via munmap, closes open file
 * descriptors, and frees process-local handle memory. Does not unlink named
 * shared memory objects from the system.
 *
 * @param[in,out] ring Pointer to ring buffer handle allocated by create or
 * attach.
 *
 * @return @ref RBIPC_OK on successful detachment.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 *
 * @see rbipc_destroy
 */
RBIPC_API RBIPC_LEAF int rbipc_detach(rbipc_ring_t *ring);

/**
 * @brief Unlink and remove the named shared memory object from the operating
 system.
 *
 * @details Calls shm_unlink() to dissociate the object name from the filesystem
 namespace.
 * Existing attached processes retain access until all handles are detached.
 *
 * @param[in] name POSIX shared memory object name (e.g. "/my_ring").
 *                 Must begin with an initial slash and contain no subsequent
 slashes.

 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p name is NULL or not a valid POSIX
 * shared-memory name (empty string, missing initial '/', embedded '/', '..'
 * components, or longer than NAME_MAX).
 * @retval RBIPC_ERR_SYS   if shm_unlink fails (e.g. ENOENT).
 *
 * @see rbipc_create
 * @see rbipc_detach
 */
RBIPC_API RBIPC_LEAF int rbipc_destroy(const char *name);

/**
 * @brief Configure the wait and backoff synchronization policy for the ring
 * handle.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in]     policy Wait policy flags (@ref RBIPC_WAIT_ZERO_SPIN, @ref
 * RBIPC_WAIT_ADAPTIVE, or @ref RBIPC_WAIT_HW_MONITOR).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL or @p policy is unsupported.
 */
RBIPC_API RBIPC_LEAF int rbipc_set_wait_policy(rbipc_ring_t *ring,
                                               uint32_t policy);

/**
 * @brief Retrieve the currently active wait and backoff synchronization policy.
 *
 * @param[in] ring Ring buffer handle.
 *
 * @return Active policy flag mask, or @ref RBIPC_WAIT_ADAPTIVE if @p ring is
 * NULL.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF uint32_t
rbipc_get_wait_policy(const rbipc_ring_t *ring);

/**
 * @brief Reserve a slot in the ring buffer for writing (Zero-Copy, Blocking).
 *
 * @details Atomically reserves the next available sequential slot using
 * ticket-based CAS. If the ring buffer is completely full, suspends the thread
 * immediately via Linux sys_futex in a zero-spin passive wait until consumers
 * release occupied slots (with an adaptive wait policy configured via @ref
 * rbipc_set_wait_policy, the thread spins briefly before suspending). On
 * success, provides direct pointer access to the shared slot buffer for
 * in-place writing.
 *
 * @param[in]  ring       Ring buffer handle.
 * @param[in]  len        Requested payload length in bytes (len <= slot_size; a
 * zero-length reservation is valid and publishes an empty message).
 * @param[out] out_buf    Direct memory pointer into the shared payload buffer.
 * @param[out] ticket     Assigned ticket number, required for subsequent commit
 * or abort.
 *
 * @return @ref RBIPC_OK on successful slot reservation.
 * @retval RBIPC_ERR_INVAL    if arguments are null or @p len exceeds configured
 * slot capacity.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has entered shutdown state.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @note The returned @p out_buf is guaranteed to be cache-line aligned (64
 * bytes).
 * @warning The caller MUST call @ref rbipc_commit_write or @ref
 * rbipc_abort_write with @p ticket.
 * @note If an error is returned after the internal ticket claim (shutdown
 * detected while waiting for the slot), the library aborts the abandoned turn
 * before returning; any residual hole is healed by the audit engine, so
 * writers never need manual cleanup of an abandoned ticket.
 *
 * @note The returned @p out_buf is guaranteed to be cache-line aligned (64
 * bytes).
 * @warning The caller MUST call @ref rbipc_commit_write or @ref
 * rbipc_abort_write with @p ticket.
 *
 * @see rbipc_commit_write
 * @see rbipc_abort_write
 * @see rbipc_reserve_write_timeout
 * @see rbipc_reserve_write_nonblock
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_reserve_write(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t len,
    void **RBIPC_RESTRICT out_buf, uint64_t *RBIPC_RESTRICT ticket);

/**
 * @brief Reserve a slot in the ring buffer for writing with timeout
 * (Zero-Copy).
 *
 * @details Identical to @ref rbipc_reserve_write, with a bounded timeout in
 * nanoseconds.
 *
 * @param[in]  ring       Ring buffer handle.
 * @param[in]  len        Requested payload length in bytes.
 * @param[in]  timeout_ns Timeout duration in nanoseconds (0 for non-blocking
 * attempt).
 * @param[out] out_buf    Direct memory pointer into the shared payload buffer.
 * @param[out] ticket     Assigned ticket number.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_TIMEOUT  if deadline expires before space becomes
 * available.
 * @retval RBIPC_ERR_FULL     if @p timeout_ns is 0 and no slot is immediately
 * vacant.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer is shutting down.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_reserve_write
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_reserve_write_timeout(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t len, uint64_t timeout_ns,
    void **RBIPC_RESTRICT out_buf, uint64_t *RBIPC_RESTRICT ticket);

/**
 * @brief Non-blocking write reservation attempt (Zero-Copy).
 *
 * @details Attempts immediate single-pass reservation of a slot. Never enters
 * futex sleep.
 *
 * @param[in]  ring       Ring buffer handle.
 * @param[in]  len        Requested payload length in bytes.
 * @param[out] out_buf    Direct memory pointer into the shared payload buffer.
 * @param[out] ticket     Assigned ticket number.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_FULL     if the ring buffer is currently full.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer is shutting down.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 *
 * @see rbipc_reserve_write
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_reserve_write_nonblock(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t len,
    void **RBIPC_RESTRICT out_buf, uint64_t *RBIPC_RESTRICT ticket);

/**
 * @brief Commit a previously reserved slot, publishing its payload to
 * consumers.
 *
 * @details CASes the slot state to COMMITTED (the commit linearization point
 * against the audit poisoners), stores the written byte length, and advances
 * the slot sequence with release memory ordering. Evaluates waiter counters
 * and triggers a sys_futex wake only if sleeping consumers are present.
 *
 * @param[in,out] ring        Ring buffer handle.
 * @param[in]     ticket      Ticket number obtained from @ref
 * rbipc_reserve_write.
 * @param[in]     written_len Actual byte length written into the payload
 * buffer.
 *
 * @return @ref RBIPC_OK on successful commit.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL or @p written_len exceeds slot
 * size.
 * @retval RBIPC_ERR_BUSY  if the slot was poisoned by the audit engine between
 * reservation and commit (e.g. this producer was preempted longer than
 * @ref RBIPC_TICKET_HOLE_GRACE_NS under load): the turn is skipped by
 * consumers and the message must be re-delivered on a fresh reservation.
 *
 * @see rbipc_reserve_write
 * @see rbipc_abort_write
 */
RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_commit_write(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket, uint32_t written_len);

/**
 * @brief Abort a previously reserved slot without publishing payload data.
 *
 * @details Marks the slot state as POISONED and increments its sequence turn.
 * Consumers encountering this slot will safely skip over it without deadlock or
 * stalling.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in]     ticket Ticket number obtained from @ref rbipc_reserve_write.
 *
 * @return @ref RBIPC_OK on successful abort.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 * @retval RBIPC_ERR_BUSY  if the turn was already poisoned or aborted before
 * this call, or — on WAIT_FREE rings without packed encoding — if a
 * cooperative helper is still executing this write turn after the bounded
 * cancel wait: the abort leaves the slot untouched and the caller must
 * retry once the helper resolves.
 *
 * @see rbipc_reserve_write
 * @see rbipc_commit_write
 */
RBIPC_API RBIPC_COLD RBIPC_LEAF int rbipc_abort_write(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket);

/**
 * @brief Acquire the next committed message for reading (Zero-Copy, Blocking).
 *
 * @details Claims the next read ticket in sequence. If the corresponding slot
 * is not yet committed, enters passive futex suspension until the producer
 * publishes the message. Audits the producer PID; if the producer crashes
 * before committing, marks the slot POISONED and returns @ref
 * RBIPC_ERR_POISONED. The claimed read ticket is released internally before
 * the error is reported (a poisoned turn can never yield a message), so the
 * caller only retries; @p ticket reports the skipped turn.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[out]    out_buf    Direct read-only pointer to payload in shared
 * memory.
 * @param[out]    out_len    Pointer receiving committed payload byte length.
 * @param[out]    ticket     Assigned ticket number (informational on @ref
 * RBIPC_ERR_POISONED; the poisoned claim is released internally).
 *
 * @return @ref RBIPC_OK on successful message acquisition.
 * @retval RBIPC_ERR_POISONED if producer crashed or the turn was poisoned by
 *         the audit hole healer; the claimed ticket is released internally
 *         and the slot recycles for the next wrap.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has been shut down and drained.
 * @retval RBIPC_ERR_INVAL    if arguments are null.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @note Payload memory remains valid until @ref rbipc_read_release is called.
 * @note If shutdown is detected while this reader waits on a not-yet-committed
 * slot, the claimed read ticket is abandoned (terminal state; nothing is lost
 * because the slot had not been published).
 * @see rbipc_read_release
 * @see rbipc_read_acquire_timeout
 * @see rbipc_read_acquire_nonblock
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_read_acquire(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void **RBIPC_RESTRICT out_buf,
    uint32_t *RBIPC_RESTRICT out_len, uint64_t *RBIPC_RESTRICT ticket);

/**
 * @brief Acquire the next committed message with timeout (Zero-Copy).
 *
 * @details Identical to @ref rbipc_read_acquire, bounded by a nanosecond
 * timeout.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[in]     timeout_ns Timeout duration in nanoseconds (0 for non-blocking
 * attempt).
 * @param[out]    out_buf    Direct read-only pointer to payload.
 * @param[out]    out_len    Pointer receiving payload length.
 * @param[out]    ticket     Assigned ticket number.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_TIMEOUT  if deadline expires before message is committed.
 * @retval RBIPC_ERR_EMPTY    if @p timeout_ns is 0 and no message is ready.
 * @retval RBIPC_ERR_POISONED if the turn was poisoned (producer crash or audit
 *         hole heal); the claimed ticket is released internally.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_read_acquire
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_read_acquire_timeout(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t timeout_ns,
    const void **RBIPC_RESTRICT out_buf, uint32_t *RBIPC_RESTRICT out_len,
    uint64_t *RBIPC_RESTRICT ticket);

/**
 * @brief Non-blocking read acquire attempt (Zero-Copy).
 *
 * @details Attempts immediate single-pass acquisition of a committed message
 * without blocking.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[out]    out_buf    Direct read-only pointer to payload.
 * @param[out]    out_len    Pointer receiving payload length.
 * @param[out]    ticket     Assigned ticket number.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_EMPTY    if no message is ready.
 * @retval RBIPC_ERR_POISONED if the turn was poisoned (producer crash or audit
 *         hole heal); the claimed ticket is released internally.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer is shut down and drained.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 *
 * @see rbipc_read_acquire
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_read_acquire_nonblock(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void **RBIPC_RESTRICT out_buf,
    uint32_t *RBIPC_RESTRICT out_len, uint64_t *RBIPC_RESTRICT ticket);

/**
 * @brief Release a consumed slot back to the ring buffer for reuse.
 *
 * @details Transitions slot state back to EMPTY and advances its turn sequence
 * by capacity. If producer threads are sleeping waiting for space, dispatches a
 * futex wakeup. On untrusted (zero-trust) rings the release is validated by a
 * sequence CAS on the committed turn (ticket + 1), so a stale or double
 * release — or a slot whose consumer lease was revoked — fails closed instead
 * of rewinding a recycled turn.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in]     ticket Ticket number obtained from @ref rbipc_read_acquire.
 *
 * @return @ref RBIPC_OK on successful slot release.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 * @retval RBIPC_ERR_TIMEOUT if the turn was already released, skipped, or had
 *         its consumer lease revoked (untrusted rings; trusted rings release
 *         unconditionally).
 *
 * @see rbipc_read_acquire
 */
RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_read_release(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint64_t ticket);

/* ============================================================================
 * Convenience Single-Slot Copy I/O Interface
 * ============================================================================
 */

/**
 * @brief Write a message into the ring buffer with timeout (Convenience Copy
 * I/O).
 *
 * @details Atomically reserves a slot, copies the payload from @p buf into the
 * shared-memory slot buffer, and commits the slot to waiting consumers.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[in]     buf        Pointer to source payload data buffer.
 * @param[in]     len        Length of payload data in bytes (must be <= slot
 * size).
 * @param[in]     timeout_ns Timeout deadline in nanoseconds (or UINT64_MAX for
 * blocking).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if @p ring or @p buf is NULL, or @p len exceeds
 * slot size.
 * @retval RBIPC_ERR_TIMEOUT  if deadline expired before a slot became vacant.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_write
 * @see rbipc_write_nonblock
 * @see rbipc_reserve_write
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_write_timeout(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void *RBIPC_RESTRICT buf,
    uint32_t len, uint64_t timeout_ns);

/**
 * @brief Write a message into the ring buffer blocking indefinitely
 * (Convenience Copy I/O).
 *
 * @param[in,out] ring Ring buffer handle.
 * @param[in]     buf  Pointer to source payload data buffer.
 * @param[in]     len  Length of payload data in bytes.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_write_timeout
 * @see rbipc_write_nonblock
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_write(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void *RBIPC_RESTRICT buf,
    uint32_t len);

/**
 * @brief Write a message into the ring buffer without blocking (Convenience
 * Copy I/O).
 *
 * @param[in,out] ring Ring buffer handle.
 * @param[in]     buf  Pointer to source payload data buffer.
 * @param[in]     len  Length of payload data in bytes.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_FULL     if the ring buffer is currently full.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_write
 * @see rbipc_write_timeout
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_write_nonblock(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void *RBIPC_RESTRICT buf,
    uint32_t len);

/**
 * @brief Read a message from the ring buffer with timeout (Convenience Copy
 * I/O).
 *
 * @details Atomically acquires the next committed slot, copies up to @p max_len
 * bytes into caller buffer @p buf, optionally returns actual message length in
 * @p out_len, and releases the slot turn back to producers.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[out]    buf        Caller-provided destination buffer.
 * @param[in]     max_len    Maximum capacity of destination buffer in bytes.
 * @param[out]    out_len    Optional pointer receiving actual payload length
 * (may be NULL).
 * @param[in]     timeout_ns Timeout deadline in nanoseconds (or UINT64_MAX for
 * blocking).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if @p ring or @p buf is NULL.
 * @retval RBIPC_ERR_TIMEOUT  if deadline expired before a slot became ready.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_POISONED if the slot was poisoned due to crashed producer.
 * @retval RBIPC_ERR_OVERFLOW if actual message length exceeds @p max_len
 * (payload truncated to @p max_len bytes, actual length returned in @p
 * out_len).
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_read
 * @see rbipc_read_nonblock
 * @see rbipc_read_acquire
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_read_timeout(
    rbipc_ring_t *RBIPC_RESTRICT ring, void *RBIPC_RESTRICT buf,
    uint32_t max_len, uint32_t *RBIPC_RESTRICT out_len, uint64_t timeout_ns);

/**
 * @brief Read a message from the ring buffer blocking indefinitely (Convenience
 * Copy I/O).
 *
 * @param[in,out] ring    Ring buffer handle.
 * @param[out]    buf     Caller-provided destination buffer.
 * @param[in]     max_len Maximum capacity of destination buffer in bytes.
 * @param[out]    out_len Optional pointer receiving actual payload length (may
 * be NULL).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_POISONED if the slot was poisoned due to crashed producer.
 * @retval RBIPC_ERR_OVERFLOW if actual message length exceeds @p max_len
 * (payload truncated to @p max_len bytes, actual length returned in @p
 * out_len).
 * @retval RBIPC_ERR_SYS      if an underlying futex syscall fails.
 *
 * @see rbipc_read_timeout
 * @see rbipc_read_nonblock
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_read(
    rbipc_ring_t *RBIPC_RESTRICT ring, void *RBIPC_RESTRICT buf,
    uint32_t max_len, uint32_t *RBIPC_RESTRICT out_len);

/**
 * @brief Read a message from the ring buffer without blocking (Convenience Copy
 * I/O).
 *
 * @param[in,out] ring    Ring buffer handle.
 * @param[out]    buf     Caller-provided destination buffer.
 * @param[in]     max_len Maximum capacity of destination buffer in bytes.
 * @param[out]    out_len Optional pointer receiving actual payload length (may
 * be NULL).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_EMPTY    if the ring buffer is currently empty.
 * @retval RBIPC_ERR_INVAL    if arguments are invalid.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 * @retval RBIPC_ERR_POISONED if the slot was poisoned due to crashed producer.
 * @retval RBIPC_ERR_OVERFLOW if actual message length exceeds @p max_len
 * (payload truncated to @p max_len bytes, actual length returned in @p
 * out_len).
 *
 * @see rbipc_read
 * @see rbipc_read_timeout
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_read_nonblock(
    rbipc_ring_t *RBIPC_RESTRICT ring, void *RBIPC_RESTRICT buf,
    uint32_t max_len, uint32_t *RBIPC_RESTRICT out_len);

/**
 * @brief Reserve a batch of contiguous slots for writing (Zero-Copy, B-Queue
 * Batching).
 *
 * @details Implements B-Queue vector batching to amortize atomic ticket claims
 * and CAS synchronization overhead over @p count slots in a single atomic
 * fetch-and-add operation.
 *
 * @param[in,out] ring         Ring buffer handle.
 * @param[in]     count        Requested slot count (must be > 0; values above
 * ring capacity are silently clamped to capacity).
 * @param[out]    iovecs       Caller-provided array of at least @p count vector
 * descriptors.
 * @param[out]    out_reserved Pointer receiving actual number of successfully
 * reserved slots.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if arguments are null or count is zero.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down.
 *
 * Stolen turns (claim stolen by the audit engine's ticket-hole healer while
 * the producer was preempted longer than @ref RBIPC_TICKET_HOLE_GRACE_NS) are
 * skipped by consumers and excluded from the reservation internally —
 * @p out_reserved shrinks and the blocking path re-claims fresh tickets
 * automatically; this call does not fail with @ref RBIPC_ERR_BUSY.
 *
 * @see rbipc_commit_write_batch
 * @see rbipc_read_acquire_batch
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_reserve_write_batch(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    rbipc_iovec_t *RBIPC_RESTRICT iovecs,
    uint32_t *RBIPC_RESTRICT out_reserved);

/**
 * @brief Reserve a batch of contiguous slots non-blocking (Zero-Copy, B-Queue
 * Batching).
 *
 * @param[in,out] ring         Ring buffer handle.
 * @param[in]     count        Requested slot count.
 * @param[out]    iovecs       Caller-allocated vector buffer.
 * @param[out]    out_reserved Pointer receiving reserved count.
 * @return RBIPC_OK on success, RBIPC_ERR_FULL if no slots available
 * immediately.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int
rbipc_reserve_write_batch_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                                   uint32_t count,
                                   rbipc_iovec_t *RBIPC_RESTRICT iovecs,
                                   uint32_t *RBIPC_RESTRICT out_reserved);

/**
 * @brief Reserve a batch of contiguous slots with timeout (Zero-Copy, B-Queue
 * Batching).
 *
 * @param[in,out] ring         Ring buffer handle.
 * @param[in]     count        Requested slot count.
 * @param[in]     timeout_ns   Timeout in nanoseconds (0 = non-blocking,
 * UINT64_MAX = blocking).
 * @param[out]    iovecs       Caller-allocated vector buffer.
 * @param[out]    out_reserved Pointer receiving reserved count.
 * @return RBIPC_OK on success, RBIPC_ERR_TIMEOUT on expiry, RBIPC_ERR_FULL if
 * nonblock full.
 *
 * Stolen turns (claim stolen by the audit engine's ticket-hole healer while
 * the producer was preempted longer than @ref RBIPC_TICKET_HOLE_GRACE_NS) are
 * skipped by consumers and excluded from the reservation internally —
 * @p out_reserved shrinks and the blocking path re-claims fresh tickets
 * automatically; this call does not fail with @ref RBIPC_ERR_BUSY.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int
rbipc_reserve_write_batch_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                                  uint32_t count, uint64_t timeout_ns,
                                  rbipc_iovec_t *RBIPC_RESTRICT iovecs,
                                  uint32_t *RBIPC_RESTRICT out_reserved);

/**
 * @brief Commit a batch of previously reserved slots.
 *
 * @details Publishes multiple reserved slots to consumers in ticket order,
 * triggering a single coalesced futex wake notification if consumers are
 * sleeping.
 *
 * @param[in,out] ring    Ring buffer handle.
 * @param[in]     count   Number of slots to commit.
 * @param[in]     tickets Array of ticket numbers from @ref
 * rbipc_reserve_write_batch.
 * @param[in]     lens    Array of written payload lengths for each slot.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if arguments are null or any length exceeds slot
 * capacity.
 * @retval RBIPC_ERR_BUSY  if a slot in the batch was poisoned by the audit
 * engine between reservation and commit: the turn is skipped by consumers and
 * the message must be re-delivered on a fresh reservation (no slots of the
 * batch are published after the poisoned one in this call).
 *
 * @see rbipc_reserve_write_batch
 */
RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_commit_write_batch(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    const uint64_t *RBIPC_RESTRICT tickets,
    const uint32_t *RBIPC_RESTRICT lens);

/**
 * @brief Commit a batch of previously reserved slots directly from @ref
 * rbipc_iovec_t descriptors.
 *
 * @details Ergonomic zero-boilerplate sibling of @ref rbipc_commit_write_batch
 * that reads each slot's @c ticket and written byte length (@c max_len)
 * directly from the @p iovecs array populated by @ref
 * rbipc_reserve_write_batch (eliminating auxiliary @c tickets[] and @c lens[]
 * stack arrays and copy loops). Callers writing fewer bytes than the slot
 * capacity simply update @c iovecs[i].max_len before calling this function.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in]     count  Number of slots to commit.
 * @param[in]     iovecs Array of at least @p count reserved descriptors.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if arguments are null, @p count is zero, or any
 *         descriptor length exceeds the maximum allowed payload size.
 * @retval RBIPC_ERR_BUSY  if a slot in the batch was poisoned by the audit
 * engine between reservation and commit: the turn is skipped by consumers and
 * the message must be re-delivered on a fresh reservation (no slots of the
 * batch are published after the poisoned one in this call).
 *
 * @see rbipc_reserve_write_batch
 * @see rbipc_abort_write_batch
 */
RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_commit_write_iovecs(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    const rbipc_iovec_t *RBIPC_RESTRICT iovecs);

/**
 * @brief Abort (poison) a batch of previously reserved slots directly from
 * @ref rbipc_iovec_t descriptors.
 *
 * @details Safely poisons @p count reserved slots (for example, the uncommitted
 * tail of a partially populated batch) so consumers never stall on a missing
 * sequence number. Emits a single coalesced CXL fence, MPK write-deny, futex
 * wake, and reactor signal for the entire batch.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in]     count  Number of reserved slots to abort.
 * @param[in]     iovecs Array of at least @p count reserved descriptors.
 *
 * @return @ref RBIPC_OK if every slot in the batch was aborted.
 * @retval RBIPC_ERR_INVAL if arguments are null or @p count is zero.
 * @retval RBIPC_ERR_BUSY  if one or more slots were already committed or
 *         aborted (remaining valid reserved slots are still aborted).
 *
 * @see rbipc_reserve_write_batch
 * @see rbipc_abort_write
 */
RBIPC_API RBIPC_COLD RBIPC_LEAF int rbipc_abort_write_batch(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    const rbipc_iovec_t *RBIPC_RESTRICT iovecs);

/**
 * @brief Acquire a batch of committed messages for reading (Zero-Copy, B-Queue
 * Batching).
 *
 * @details Claims up to @p count contiguous committed slots in a single atomic
 * claim.
 *
 * @param[in,out] ring         Ring buffer handle.
 * @param[in]     count        Maximum number of messages to acquire (values
 * above ring capacity are silently clamped to capacity).
 * @param[out]    rovecs       Caller-provided array of at least @p count vector
 * descriptors.
 * @param[out]    out_acquired Pointer receiving number of messages successfully
 * acquired.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL    if arguments are null or count is zero.
 * @retval RBIPC_ERR_SHUTDOWN if ring buffer has shut down and drained.
 *
 * @note In untrusted mode a poisoned slot within the acquired run is returned
 * with @c rovecs[i].buf == NULL and @c len == 0. The slot is still part of the
 * claimed run and MUST be released via @ref rbipc_read_release_batch, but its
 * @c buf MUST NOT be dereferenced.
 *
 * @see rbipc_read_release_batch
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_read_acquire_batch(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    rbipc_rovec_t *RBIPC_RESTRICT rovecs,
    uint32_t *RBIPC_RESTRICT out_acquired);

/**
 * @brief Acquire a batch of committed messages non-blocking (Zero-Copy, B-Queue
 * Batching).
 *
 * @param[in,out] ring         Ring buffer handle.
 * @param[in]     count        Maximum number of messages to acquire.
 * @param[out]    rovecs       Caller-provided array of at least @p count vector
 * descriptors.
 * @param[out]    out_acquired Pointer receiving number of messages successfully
 * acquired.
 * @return RBIPC_OK on success, RBIPC_ERR_EMPTY if no messages available
 * immediately.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int
rbipc_read_acquire_batch_nonblock(rbipc_ring_t *RBIPC_RESTRICT ring,
                                  uint32_t count,
                                  rbipc_rovec_t *RBIPC_RESTRICT rovecs,
                                  uint32_t *RBIPC_RESTRICT out_acquired);

/**
 * @brief Acquire a batch of committed messages with timeout (Zero-Copy, B-Queue
 * Batching).
 *
 * @param[in,out] ring         Ring buffer handle.
 * @param[in]     count        Maximum number of messages to acquire.
 * @param[in]     timeout_ns   Timeout in nanoseconds (0 = non-blocking,
 * UINT64_MAX = blocking).
 * @param[out]    rovecs       Caller-provided array of at least @p count vector
 * descriptors.
 * @param[out]    out_acquired Pointer receiving number of messages successfully
 * acquired.
 * @return RBIPC_OK on success, RBIPC_ERR_TIMEOUT on expiry, RBIPC_ERR_EMPTY if
 * nonblock empty.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_HOT RBIPC_LEAF int
rbipc_read_acquire_batch_timeout(rbipc_ring_t *RBIPC_RESTRICT ring,
                                 uint32_t count, uint64_t timeout_ns,
                                 rbipc_rovec_t *RBIPC_RESTRICT rovecs,
                                 uint32_t *RBIPC_RESTRICT out_acquired);

/**
 * @brief Release a batch of consumed slots back to the ring buffer.
 *
 * @details Releases an array of consumed tickets in a single vector sweep,
 * notifying waiting producers with a single coalesced wakeup.
 *
 * @param[in,out] ring    Ring buffer handle.
 * @param[in]     count   Number of slots to release.
 * @param[in]     tickets Array of ticket numbers from @ref
 * rbipc_read_acquire_batch.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if arguments are null or count is zero.
 * @retval RBIPC_ERR_TIMEOUT if one or more slots were already released,
 *         skipped, or had their consumer lease revoked (untrusted rings
 *         validate each release with a sequence CAS on the committed turn;
 *         such slots are left untouched and reported).
 *
 * @see rbipc_read_acquire_batch
 */
RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_read_release_batch(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    const uint64_t *RBIPC_RESTRICT tickets);

/**
 * @brief Release a batch of consumed slots directly from @ref rbipc_rovec_t
 * descriptors.
 *
 * @details Ergonomic zero-boilerplate sibling of @ref rbipc_read_release_batch
 * that reads each slot's @c ticket directly from the @p rovecs array populated
 * by @ref rbipc_read_acquire_batch (eliminating auxiliary @c tickets[] arrays
 * and extraction loops). Handles poisoned slots (@c buf == NULL) seamlessly.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[in]     count  Number of slots to release.
 * @param[in]     rovecs Array of at least @p count acquired descriptors.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if arguments are null or count is zero.
 * @retval RBIPC_ERR_TIMEOUT if one or more slots had their consumer lease
 *         revoked before release, or were already released/skipped (untrusted
 *         rings validate each release with a sequence CAS on the committed
 *         turn; such slots are left untouched and reported).
 *
 * @see rbipc_read_acquire_batch
 * @see rbipc_read_release_batch
 */
RBIPC_API RBIPC_HOT RBIPC_LEAF int rbipc_read_release_rovecs(
    rbipc_ring_t *RBIPC_RESTRICT ring, uint32_t count,
    const rbipc_rovec_t *RBIPC_RESTRICT rovecs);

/**
 * @defgroup rbipc_streaming Streaming & Cache-Bypassing I/O Operations
 * @brief Non-temporal streaming stores for large payloads (at or above the
 * detected streaming threshold: three quarters of the L3 cache size, floored
 * at 256 KB; see @ref rbipc_get_hardware_profile).
 * @{
 */

/**
 * @brief Copy memory using cache-bypassing non-temporal streaming stores.
 *
 * @details Utilizes hardware streaming store instructions (AVX2
 * _mm256_stream_si256, SSE2 _mm_stream_si128, or ARM NEON/stnp) and memory
 * fences to bypass L1/L2 cache hierarchies, preventing cache line eviction of
 * ring buffer control structures.
 *
 * @param[out] dst  Destination buffer (must be valid memory).
 * @param[in]  src  Source data buffer.
 * @param[in]  size Number of bytes to copy.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p dst or @p src is NULL.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_stream_copy(
    void *RBIPC_RESTRICT dst, const void *RBIPC_RESTRICT src, size_t size);

/**
 * @brief Reserve a slot, copy payload via non-temporal streaming stores, and
 * commit.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[in]     src        Source payload buffer.
 * @param[in]     len        Length in bytes of payload to transmit.
 * @param[out]    out_ticket Location to receive assigned ticket.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if arguments are invalid or @p len exceeds slot
 * capacity.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_write_stream(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void *RBIPC_RESTRICT src,
    uint32_t len, uint64_t *RBIPC_RESTRICT out_ticket);

/**
 * @brief Non-blocking variant of @ref rbipc_write_stream using non-temporal
 * streaming stores.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[in]     src        Source payload buffer.
 * @param[in]     len        Length in bytes of payload to transmit.
 * @param[out]    out_ticket Location to receive assigned ticket.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_FULL  if ring buffer is currently full.
 * @retval RBIPC_ERR_INVAL if arguments are invalid or @p len exceeds slot
 * capacity.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_write_stream_nonblock(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void *RBIPC_RESTRICT src,
    uint32_t len, uint64_t *RBIPC_RESTRICT out_ticket);

/**
 * @brief Timeout-bounded variant of @ref rbipc_write_stream using non-temporal
 * streaming stores.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[in]     src        Source payload buffer.
 * @param[in]     len        Length in bytes of payload to transmit.
 * @param[in]     timeout_ns Bounded deadline duration in nanoseconds (0 =
 * non-blocking).
 * @param[out]    out_ticket Location to receive assigned ticket.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_TIMEOUT if deadline expires before slot availability.
 * @retval RBIPC_ERR_FULL    if non-blocking attempt found full ring.
 * @retval RBIPC_ERR_INVAL   if arguments are invalid or @p len exceeds slot
 * capacity.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_write_stream_timeout(
    rbipc_ring_t *RBIPC_RESTRICT ring, const void *RBIPC_RESTRICT src,
    uint32_t len, uint64_t timeout_ns, uint64_t *RBIPC_RESTRICT out_ticket);
/** @} */

/**
 * @brief Signal cooperative shutdown to all waiting producers and consumers.
 *
 * @details Atomically sets the shutdown flag and executes futex wakeups across
 * both producer and consumer channels to awaken blocked workers.
 *
 * @param[in,out] ring Ring buffer handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 *
 * @see rbipc_detach
 */
RBIPC_API RBIPC_LEAF int rbipc_signal_shutdown(rbipc_ring_t *ring);

/**
 * @brief Convenience alias for @ref rbipc_signal_shutdown.
 *
 * @param[in,out] ring Ring buffer handle.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 *
 * @see rbipc_signal_shutdown
 */
RBIPC_API RBIPC_LEAF int rbipc_shutdown(rbipc_ring_t *ring);

/**
 * @brief Enable asynchronous eventfd signaling on the ring buffer handle.
 *
 * @details Creates a non-blocking, close-on-exec eventfd (EFD_NONBLOCK |
 * EFD_CLOEXEC) associated with this ring buffer handle for integration with
 * Linux epoll reactors (Tokio, libuv, epoll_wait) and io_uring. When messages
 * are committed or released, a notification is dispatched to wake epoll
 * listeners.
 *
 * @note Reactor topology contract: a shared ring supports exactly one eventfd
 * object with exactly one draining waiter. The signal path writes to the
 * committing handle's bound descriptor and is coalesced by the shared
 * NAPI-style latch (@c hdr->eventfd_signaled), so every participating handle
 * must bind the SAME eventfd object (create it here and transmit it to peers
 * via SCM_RIGHTS, or bind the peer-created fd via @ref rbipc_set_eventfd);
 * handles bound to different eventfd objects only ever wake their own
 * reactor, and a second concurrent drainer would consume the peer's counter
 * value. Drain exclusively from the designated reactor thread via @ref
 * rbipc_eventfd_drain.
 *
 * The signal path writes 1 to the eventfd counter and intentionally discards
 * the write() result: a saturated counter (ULLONG_MAX pending) means a
 * wakeup is already pending for the drainer and the NAPI latch stays armed,
 * so no subsequent edge is lost.
 *
 * @param[in,out] ring   Ring buffer handle.
 * @param[out]    out_fd Pointer receiving the eventfd file descriptor. When
 * multiple threads enable the eventfd concurrently, the first enabler wins
 * the install; the losers close their own descriptor and receive the
 * winner's already-installed one through @p out_fd.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if arguments are null.
 * @retval RBIPC_ERR_SYS   if eventfd(2) descriptor creation fails, or the
 * signal write to a just-created descriptor fails.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_enable_eventfd(
    rbipc_ring_t *RBIPC_RESTRICT ring, int *RBIPC_RESTRICT out_fd);

/**
 * @brief Bind an existing external eventfd descriptor to the ring buffer
 * handle.
 *
 * @details In multi-process topologies, file descriptor integers are private to
 * each process's local descriptor table and cannot simply be read from shared
 * memory. To establish cross-process reactor signaling, one process enables the
 * eventfd via @ref rbipc_enable_eventfd, transmits it to peer processes via
 * UNIX domain socket ancillary message passing (@ref rbipc_ipc_send_fds /
 * @ref rbipc_ipc_recv_fds) using SCM_RIGHTS, and the receiving processes bind
 * the duplicate descriptor to their ring handles using this function.
 *
 * @note Reactor topology contract (see @ref rbipc_enable_eventfd): all
 * participating handles must bind the SAME eventfd object and exactly one
 * designated reactor thread may drain it — handles bound to different eventfd
 * objects only ever wake their own reactor, and a second concurrent drainer
 * would consume the peer's counter value.
 *
 * @param[in,out] ring     Ring buffer handle.
 * @param[in]     event_fd Open eventfd descriptor (must be >= 0).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if ring is null, event_fd is negative, or the
 *         descriptor is not a kernel eventfd object. The reactor's signal
 *         path writes 8 bytes into the bound descriptor, so binding any other
 *         object (e.g. a memfd or pipe) is rejected instead of being corrupted
 *         on the first producer wakeup.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_set_eventfd(
    rbipc_ring_t *RBIPC_RESTRICT ring, int event_fd);

/**
 * @brief Retrieve the currently bound eventfd file descriptor from the ring
 * buffer handle.
 *
 * @param[in]  ring   Ring buffer handle.
 * @param[out] out_fd Pointer receiving the bound eventfd descriptor.
 *
 * @return @ref RBIPC_OK if an eventfd is bound and descriptor returned.
 * @retval RBIPC_ERR_INVAL if arguments are null.
 * @retval RBIPC_ERR_NOTSUP if no eventfd is currently bound to the ring handle.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_get_eventfd(
    const rbipc_ring_t *RBIPC_RESTRICT ring, int *RBIPC_RESTRICT out_fd);

/**
 * @brief Drain accumulated counter notifications from the bound eventfd.
 *
 * @note Only the designated single reactor thread may drain (reactor topology
 * contract, see @ref rbipc_enable_eventfd): a second concurrent drainer would
 * consume the peer's counter value and miss the edge, and draining re-arms the
 * shared NAPI coalescing latch.
 *
 * @param[in] ring Ring buffer handle with bound eventfd.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if ring is null.
 * @retval RBIPC_ERR_NOTSUP if no eventfd is bound.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_eventfd_drain(
    const rbipc_ring_t *RBIPC_RESTRICT ring);

/**
 * @brief Retrieve configured maximum slot payload size in bytes.
 *
 * @param[in] ring Pointer to active ring buffer handle.
 * @return Slot payload capacity in bytes, or 0 if ring is null.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF uint32_t
rbipc_get_slot_size(const rbipc_ring_t *ring);

/**
 * @brief Retrieve configured ring buffer slot capacity (power-of-two slot
 * count).
 *
 * @param[in] ring Pointer to active ring buffer handle.
 * @return Ring slot capacity, or 0 if @p ring is null.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF uint32_t
rbipc_get_capacity(const rbipc_ring_t *ring);

/**
 * @brief Retrieve underlying shared memory file descriptor.
 *
 * @param[in] ring Ring buffer handle.
 *
 * @return Non-negative file descriptor on success, or -1 on invalid argument.
 *
 * @see rbipc_attach_fd
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF int rbipc_get_fd(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether ring operates in Tier 2 trusted mode.
 *
 * @param[in] ring Ring buffer handle.
 * @return true if trusted mode is active, false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_trusted(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether ring operates in Tier 3 64-bit packed descriptor mode.
 *
 * @param[in] ring Ring buffer handle.
 * @return true if packed mode is active, false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_packed(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether ring buffer memory is backed by HugeTLB 2MB pages.
 *
 * @param[in] ring Ring buffer handle.
 * @return true if HugeTLB pages back the ring buffer, false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_hugetlb(
    const rbipc_ring_t *ring);

/**
 * @brief Probe whether HugeTLB 2MB huge page allocation is supported and
 * available on the host.
 *
 * @return true if HugeTLB 2MB pages can be allocated in the current
 * kernel/container, false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF bool rbipc_shm_hugetlb_available(void);

/**
 * @brief Collect a point-in-time snapshot of ring buffer telemetry metrics.
 *
 * @details Captures memory geometry, current ticket positions, active
 * producer/consumer counts, and futex waiter metrics into @p out_stats. The
 * geometry fields (@p capacity, @p slot_size) report the attach-time cached
 * values rather than re-reading the live shared header, so the snapshot is
 * self-consistent even if a peer reconfigures the ring concurrently.
 *
 * @param[in]  ring      Ring buffer handle.
 * @param[out] out_stats Output statistics snapshot structure.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring or @p out_stats is NULL.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_get_stats(
    const rbipc_ring_t *RBIPC_RESTRICT ring,
    rbipc_stats_t *RBIPC_RESTRICT out_stats);

/**
 * @brief Collect an instantaneous histogram of slot states across the ring
 * buffer.
 *
 * @details Iterates over all capacity slot descriptors using relaxed atomic
 * loads, categorizing slots into lifecycle states and computing the maximum
 * elapsed lease age. Because this function only performs read-only inspection
 * on demand, it incurs zero overhead during normal producer/consumer operation.
 * Zero-Trust invariant: iteration and the reported @c capacity field are
 * bounded by the attach-time validated cached capacity; the live shared
 * @c hdr->capacity is never re-read for array indexing (an attached peer can
 * rewrite it, CRC included).
 *
 * @param[in]  ring            Ring buffer handle.
 * @param[out] out_slot_stats  Destination structure to receive the slot
 * histogram.
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring or @p out_slot_stats is NULL.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_get_slot_stats(
    const rbipc_ring_t *RBIPC_RESTRICT ring,
    rbipc_slot_stats_t *RBIPC_RESTRICT out_slot_stats);

/**
 * @defgroup rbipc_lease Consumer Lease Timeouts & Head-of-Line Defense
 * @brief Dynamic consumer lease configuration and head-of-line blocking
 * mitigation.
 * @{
 */

/**
 * @brief Configure consumer slot holding lease duration in nanoseconds.
 *
 * @param[in,out] ring             Ring buffer handle.
 * @param[in]     lease_timeout_ns Maximum lease duration in nanoseconds (0 to
 * disable).
 *
 * @return @ref RBIPC_OK on success.
 * @retval RBIPC_ERR_INVAL if @p ring is NULL.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_set_lease_timeout(
    rbipc_ring_t *ring, uint64_t lease_timeout_ns);

/**
 * @brief Retrieve current consumer slot holding lease duration in nanoseconds.
 *
 * @param[in] ring Ring buffer handle.
 *
 * @return Lease timeout in nanoseconds (0 if disabled or invalid ring).
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF uint64_t
rbipc_get_lease_timeout(const rbipc_ring_t *ring);

/**
 * @brief Audit ring buffer and proactively revoke expired consumer leases.
 *
 * @details Zero-Trust invariant: slot iteration and index computations are
 * bounded by the attach-time validated cached capacity; the live shared
 * @c hdr->capacity is never re-read for array indexing (an attached peer can
 * rewrite it, CRC included).
 *
 * @param[in,out] ring Ring buffer handle.
 *
 * @return Number of expired leases revoked (>= 0), or negative error code.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF int rbipc_revoke_expired_leases(
    rbipc_ring_t *ring);
/** @} */

/**
 * @brief Convert an error code into a human-readable description string.
 *
 * @param[in] err Return code from any librbipc API function.
 *
 * @return Static constant string describing the status code.
 */
RBIPC_API RBIPC_RETURNS_NONNULL RBIPC_CONST RBIPC_COLD RBIPC_LEAF const char *
rbipc_strerror(int err);

/**
 * @brief Map a standard Linux system errno value to the corresponding librbipc
 * status code.
 *
 * @details Integrators implementing custom wait or I/O loops around the
 * low-level librbipc primitives can normalize raw system errno values (e.g.
 * from futex(2), read(2), or their own syscalls) into the same status domain
 * every librbipc API function returns, and feed the result to @ref
 * rbipc_strerror or @ref rbipc_error_format for reporting. Unrecognized errno
 * values map to @ref RBIPC_ERR_SYS.
 *
 * Mapping table: 0 → @ref RBIPC_OK, <tt>EINVAL</tt> → @ref RBIPC_ERR_INVAL,
 * <tt>ENOMEM</tt> → @ref RBIPC_ERR_NOMEM, <tt>EEXIST</tt> → @ref
 * RBIPC_ERR_EXISTS, <tt>ETIMEDOUT</tt> → @ref RBIPC_ERR_TIMEOUT,
 * <tt>EBUSY</tt>/<tt>EAGAIN</tt> → @ref RBIPC_ERR_BUSY,
 * <tt>EOPNOTSUPP</tt>/<tt>ENOSYS</tt> → @ref RBIPC_ERR_NOTSUP, anything else →
 * @ref RBIPC_ERR_SYS.
 *
 * @param[in] err System errno value (e.g. the <tt>errno</tt> variable after a
 * failed syscall, or the negative value negated back).
 *
 * @return The librbipc status code corresponding to @p err.
 *
 * @note Thread-safe and signal-safe: pure classification, no global state.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF int rbipc_errno_to_status(
    int err);

/**
 * @brief Format a composite human-readable diagnostic combining a librbipc
 * status code and an optional system errno.
 *
 * @details Produces a single-line diagnostic string of the form
 * <tt>"&lt;status description&gt; (system errno &lt;N&gt;: &lt;errno
 * description&gt;)"</tt> when @p sys_errno is non-zero, or just the status
 * description otherwise. Intended for logging and error reporting paths in
 * applications built on librbipc.
 *
 * The implementation is thread-safe: it composes via strerror_r() into a
 * per-thread buffer and never touches shared static storage, so concurrent
 * callers from multiple threads/processes cannot corrupt each other's
 * messages.
 *
 * @param[in]  status    librbipc status code (e.g. a return value of any
 * librbipc API function).
 * @param[in]  sys_errno System errno value, or 0 if no system error is
 * associated with @p status.
 * @param[out] buf       Destination buffer for the NUL-terminated diagnostic
 * string.
 * @param[in]  buf_size  Capacity of @p buf in bytes.
 *
 * @return Pointer to @p buf on success; @p buf unchanged (and typically NULL)
 * when @p buf is NULL or @p buf_size is 0. The string is truncated to fit
 * @p buf_size.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_LEAF char *rbipc_error_format(int status,
                                                              int sys_errno,
                                                              char *buf,
                                                              size_t buf_size);

/**
 * @defgroup rbipc_nextgen Next-Generation Architectural Innovations & Hardware
 * Accelerators
 * @brief Public APIs for Wait-Free wCQ, Intel MPK/mseal, Intel DSA, UINTR, CXL,
 * and io_uring.
 * @{
 */

/**
 * @brief Query whether ring operates in Bounded Wait-Free Helping mode
 * (Nikolaev wCQ).
 *
 * @param[in] ring Ring buffer handle.
 * @return true if wait-free helping is active, false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_wait_free(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether ring operates in Zero-Trust Isolated mode (Intel MPK /
 * mseal).
 *
 * @param[in] ring Ring buffer handle.
 * @return true if hardware MPK / mseal domain isolation is active, false
 * otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_isolated(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether ring buffer operates over a CXL disaggregated memory
 * fabric.
 *
 * @param[in] ring Ring buffer handle.
 * @return true if backed by a CXL DAX device, false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_cxl(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether the ring uses the ABI v3 SoA contiguous sequence array.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool rbipc_ring_is_soa(
    const rbipc_ring_t *ring);

/**
 * @brief Query whether the ring uses SCQ Cache_Remap index permutation
 *        (@ref RBIPC_FLAG_CACHE_REMAP).
 *
 * @param[in] ring Ring buffer handle.
 * @return true if Cache_Remap permutation is enabled; false otherwise.
 */
RBIPC_NODISCARD RBIPC_API RBIPC_PURE RBIPC_LEAF bool
rbipc_ring_is_cache_remapped(const rbipc_ring_t *ring);

/**
 * @brief Probe whether host CPU and OS kernel support Intel Memory Protection
 * Keys (MPK/PKU).
 *
 * @return true if hardware protection keys are available and functional.
 */
RBIPC_NODISCARD RBIPC_API bool rbipc_mpk_available(void);

/**
 * @brief Probe whether host Linux kernel supports virtual memory sealing
 * (SYS_mseal, Linux 6.10+).
 *
 * @return true if mseal system call is functional.
 */
RBIPC_NODISCARD RBIPC_API bool rbipc_mseal_available(void);

/**
 * @brief Probe whether host hardware supports Intel Data Streaming Accelerator
 * (DSA).
 *
 * @return true if on-chip DSA accelerators and user work queues are accessible.
 */
RBIPC_NODISCARD RBIPC_API bool rbipc_dma_available(void);

/**
 * @brief Writes payload via asynchronous hardware DMA offload (Intel DSA) or
 * streaming fallback.
 *
 * @details Blocking variant: waits for ring space and for the device
 * completion without a deadline.
 *
 * @note Zero-length contract: unlike the single-slot and streaming copy APIs
 * (which accept @p len == 0 and publish empty messages), the DMA path requires
 * @p len >= 1 — a zero-byte DMA descriptor is rejected with @ref
 * RBIPC_ERR_INVAL.
 *
 * @param[in,out] ring Ring buffer handle.
 * @param[in]     buf  Source payload buffer.
 * @param[in]     len  Payload byte count.
 * @return @ref RBIPC_OK on success, negative error code on failure.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_write_dma(rbipc_ring_t *ring,
                                              const void *buf, size_t len);

/**
 * @brief Writes payload non-blocking via asynchronous hardware DMA offload
 * (Intel DSA) or streaming fallback.
 *
 * @details "Non-blocking" applies to ring-space acquisition (fails fast with
 * @ref RBIPC_ERR_FULL when the ring is full); the device completion must still
 * be awaited before the payload can be committed.
 *
 * @param[in,out] ring Ring buffer handle.
 * @param[in]     buf  Source payload buffer.
 * @param[in]     len  Payload byte count.
 * @return @ref RBIPC_OK on success, @ref RBIPC_ERR_FULL if ring is full, or
 *         negative error code on failure.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_write_dma_nonblock(rbipc_ring_t *ring,
                                                       const void *buf,
                                                       size_t len);

/**
 * @brief Writes payload via asynchronous hardware DMA offload with bounded
 * timeout.
 *
 * @details The deadline bounds both the ring-reservation wait and the device
 * completion poll. On a device-completion timeout the payload is NOT
 * published: the turn is left reserved (the in-flight transfer may still be
 * writing the slot buffer, so neither a CPU fallback copy nor a commit is
 * safe) and the slot is recovered by the audit engine when the process
 * exits.
 *
 * @param[in,out] ring       Ring buffer handle.
 * @param[in]     buf        Source payload buffer.
 * @param[in]     len        Payload byte count.
 * @param[in]     timeout_ns Maximum deadline in nanoseconds (0 = non-blocking
 *                           reserve; the device completion wait is not
 *                           bounded by the non-blocking flag).
 * @return @ref RBIPC_OK on success, @ref RBIPC_ERR_TIMEOUT if the deadline
 *         expired while waiting for ring space or device completion, or
 *         negative error code on failure.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_write_dma_timeout(rbipc_ring_t *ring,
                                                      const void *buf,
                                                      size_t len,
                                                      uint64_t timeout_ns);

/**
 * @brief Probe whether host CPU and kernel support user-space hardware
 * interrupts (UINTR / SENDUIPI).
 *
 * @return true if user interrupts are supported.
 */
RBIPC_NODISCARD RBIPC_API bool rbipc_uintr_available(void);

/**
 * @brief Probe whether host system has accessible CXL memory devices or DAX
 * mappings.
 *
 * @return true if CXL topology devices are detected.
 */
RBIPC_NODISCARD RBIPC_API bool rbipc_cxl_available(void);

/**
 * @brief Creates a shared memory ring mapped over a persistent CXL DAX device.
 *
 * @note The @p dax_path descriptor is used as an opaque persistent backing
 * file: any openable (O_CREAT-eligible) regular file or device node is
 * accepted and the CXL cache-flush discipline is applied on top. DAX device
 * semantics are NOT verified — callers must pass a real DAX device node for
 * actual persistent-memory guarantees.
 *
 * @param[in]  dax_path  Path to CXL DAX device (/dev/daxX.Y), or NULL for
 * auto-probe.
 * @param[in]  capacity  Slot capacity (strictly a power of two).
 * @param[in]  slot_size Payload byte capacity per slot.
 * @param[in]  flags     Creation and role flags.
 * @param[out] out_ring  Pointer receiving initialized ring handle.
 * @return @ref RBIPC_OK on success, error code otherwise.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_create_cxl(const char *dax_path,
                                               size_t capacity,
                                               size_t slot_size, uint32_t flags,
                                               rbipc_ring_t **out_ring);

/**
 * @brief Probe whether host Linux kernel supports the io_uring asynchronous
 * subsystem.
 *
 * @details The probe performs a real io_uring_setup(2) syscall (creating and
 * immediately closing a kernel io_uring instance) once, then caches the
 * result — the one-time side effect is inherent to kernel capability
 * detection.
 *
 * @return true if io_uring is functional.
 */
RBIPC_NODISCARD RBIPC_API bool rbipc_uring_available(void);

/**
 * @brief Pre-registers ring buffer memory slices with an existing Linux
 * io_uring instance.
 *
 * @param[in] ring     Attached ring buffer handle.
 * @param[in] uring_fd Open io_uring file descriptor.
 * @return @ref RBIPC_OK on success, error code otherwise.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_uring_register_ring(
    const rbipc_ring_t *ring, int uring_fd);

/**
 * @struct rbipc_uring_ring_info_t
 * @brief Kernel-returned io_uring SQ/CQ geometry and mmap offsets.
 */
typedef struct {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t flags;
    uint32_t features;
    uint32_t sq_off_head;
    uint32_t sq_off_tail;
    uint32_t sq_off_ring_mask;
    uint32_t sq_off_ring_entries;
    uint32_t sq_off_array;
    uint32_t cq_off_head;
    uint32_t cq_off_tail;
    uint32_t cq_off_ring_mask;
    uint32_t cq_off_ring_entries;
    uint32_t cq_off_cqes;
} rbipc_uring_ring_info_t;

/**
 * @brief Creates an io_uring instance pre-bound to the ring's fixed buffers
 *        and optionally returns SQ/CQ mmap geometry offsets.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_uring_create_ex(
    const rbipc_ring_t *ring, unsigned int entries, uint32_t flags,
    int *out_uring_fd, rbipc_uring_ring_info_t *out_info);

/**
 * @brief Creates an optimized io_uring instance pre-bound to the ring's fixed
 * memory buffers.
 *
 * @param[in]  ring         Attached ring buffer handle (or NULL).
 * @param[in]  entries      Submission queue entry count (power of two).
 * @param[in]  flags        io_uring setup flags (e.g. IORING_SETUP_SQPOLL).
 * @param[out] out_uring_fd Pointer receiving created io_uring file descriptor.
 * @return @ref RBIPC_OK on success, error code otherwise.
 */
RBIPC_NODISCARD RBIPC_API int rbipc_uring_create(const rbipc_ring_t *ring,
                                                 unsigned int entries,
                                                 uint32_t flags,
                                                 int *out_uring_fd);

/**
 * @brief Closes an io_uring instance created via rbipc_uring_create().
 *
 * @param[in] uring_fd Open io_uring file descriptor to close.
 */
RBIPC_API void rbipc_uring_destroy(int uring_fd);
/** @} */

#ifdef __cplusplus
}
#endif

#ifndef RBIPC_IPC_H
#include "rbipc_ipc.h"
#endif

#ifndef RBIPC_PUBSUB_H
#include "rbipc_pubsub.h"
#endif

#endif /* RBIPC_H */
