/**
 * @file rbipc_cstd.h
 * @brief Internal ISO C standard-name compatibility polyfills (C2y/C23 -> C11
 * -> C99).
 *
 * @details Public headers (`include/rbipc*.h`) stay strictly namespace-clean by
 * defining only reserved `RBIPC_*` macros and never including `<stdatomic.h>`
 * or `<assert.h>`. Internal library translation units, tests, tools, and
 * benchmarks include this header to obtain standard-name ergonomics (`nullptr`,
 * `alignas`, `alignof`, `static_assert`, `<stdatomic.h>` API) across C99, C11,
 * C17, provisional C2x, C23, and C2y.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_CSTD_H
#define RBIPC_CSTD_H

#include "rbipc.h"

#ifndef __cplusplus

/* Layer 1 (complete ISO C23 / C2y): native nullptr, alignas, alignof,
 * static_assert, thread_local, bool/true/false. */
#if RBIPC_CSTD_C23
#include <stdatomic.h>

/* Layer 2 (ISO C11 / C17 / provisional C2x): standard headers + nullptr shim.
 * Clang 16-17 -std=c2x already provides native `nullptr` (and uses it inside
 * <stddef.h> `typedef typeof(nullptr) nullptr_t`), so gate the macro polyfill
 * on Clang's `__is_identifier(nullptr)` feature check.
 */
#elif RBIPC_CSTD_C11
#include <assert.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#if defined(__is_identifier)
#if __is_identifier(nullptr)
#ifndef nullptr
#define nullptr ((void *)0)
#endif
#endif
#elif !defined(nullptr)
#define nullptr ((void *)0)
#endif

/* Layer 3 (ISO C99): standard-name polyfills + __atomic_* <stdatomic.h> parity.
 */
#else
#include <stdbool.h>
#ifndef alignas
#define alignas(x) RBIPC_ALIGNAS(x)
#endif
#ifndef alignof
#define alignof(T) RBIPC_ALIGNOF(T)
#endif
#ifndef nullptr
#define nullptr ((void *)0)
#endif
#ifndef static_assert
#define static_assert(cond, msg) RBIPC_STATIC_ASSERT(cond, msg)
#endif

#if defined(__GNUC__) || defined(__clang__)
typedef bool atomic_bool;
typedef int atomic_int;
typedef unsigned int atomic_uint;
typedef long atomic_long;
typedef unsigned long atomic_ulong;
typedef long long atomic_llong;
typedef unsigned long long atomic_ullong;
typedef size_t atomic_size_t;
typedef uintptr_t atomic_uintptr_t;
typedef enum rbipc_memory_order {
    memory_order_relaxed = __ATOMIC_RELAXED,
    memory_order_consume = __ATOMIC_CONSUME,
    memory_order_acquire = __ATOMIC_ACQUIRE,
    memory_order_release = __ATOMIC_RELEASE,
    memory_order_acq_rel = __ATOMIC_ACQ_REL,
    memory_order_seq_cst = __ATOMIC_SEQ_CST
} memory_order;
#define ATOMIC_VAR_INIT(val) (val)
#define atomic_init(obj, val) (*(obj) = (val))
#define atomic_load_explicit(obj, mo) __atomic_load_n((obj), (mo))
#define atomic_load(obj) __atomic_load_n((obj), __ATOMIC_SEQ_CST)
#define atomic_store_explicit(obj, val, mo) __atomic_store_n((obj), (val), (mo))
#define atomic_store(obj, val) __atomic_store_n((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_exchange_explicit(obj, val, mo)                                 \
    __atomic_exchange_n((obj), (val), (mo))
#define atomic_exchange(obj, val)                                              \
    __atomic_exchange_n((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_add_explicit(obj, val, mo)                                \
    __atomic_fetch_add((obj), (val), (mo))
#define atomic_fetch_add(obj, val)                                             \
    __atomic_fetch_add((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_sub_explicit(obj, val, mo)                                \
    __atomic_fetch_sub((obj), (val), (mo))
#define atomic_fetch_sub(obj, val)                                             \
    __atomic_fetch_sub((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_or_explicit(obj, val, mo)                                 \
    __atomic_fetch_or((obj), (val), (mo))
#define atomic_fetch_or(obj, val)                                              \
    __atomic_fetch_or((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_and_explicit(obj, val, mo)                                \
    __atomic_fetch_and((obj), (val), (mo))
#define atomic_fetch_and(obj, val)                                             \
    __atomic_fetch_and((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_xor_explicit(obj, val, mo)                                \
    __atomic_fetch_xor((obj), (val), (mo))
#define atomic_fetch_xor(obj, val)                                             \
    __atomic_fetch_xor((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_strong_explicit(obj, exp, des, succ, fail)     \
    __atomic_compare_exchange_n((obj), (exp), (des), 0, (succ), (fail))
#define atomic_compare_exchange_strong(obj, exp, des)                          \
    __atomic_compare_exchange_n((obj), (exp), (des), 0, __ATOMIC_SEQ_CST,      \
                                __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_weak_explicit(obj, exp, des, succ, fail)       \
    __atomic_compare_exchange_n((obj), (exp), (des), 1, (succ), (fail))
#define atomic_compare_exchange_weak(obj, exp, des)                            \
    __atomic_compare_exchange_n((obj), (exp), (des), 1, __ATOMIC_SEQ_CST,      \
                                __ATOMIC_SEQ_CST)
#define atomic_thread_fence(mo) __atomic_thread_fence((mo))
#define atomic_signal_fence(mo) __atomic_signal_fence((mo))
#else
#error "librbipc C99 mode requires GCC or Clang __atomic_* builtins"
#endif
#endif /* RBIPC_CSTD_C23 / C11 / C99 */

/**
 * @def RBIPC_TSAN_ENABLED
 * @brief Non-zero when compiled under ThreadSanitizer (GCC or Clang).
 */
#if defined(__SANITIZE_THREAD__)
#define RBIPC_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define RBIPC_TSAN_ENABLED 1
#else
#define RBIPC_TSAN_ENABLED 0
#endif
#else
#define RBIPC_TSAN_ENABLED 0
#endif

/**
 * @brief Portable standalone memory fence with localized GCC `-Wtsan` scoping.
 *
 * @details Genuine Dekker Store-Load (`memory_order_seq_cst`) and seqlock
 *          fences between distinct atomic objects require ISO C
 *          `atomic_thread_fence()`. GCC emits `-Wtsan` on standalone fences
 *          under `-fsanitize=thread` (whereas Clang compiles them silently);
 *          localizing the pragma strictly to this single helper preserves
 *          global `-Werror` / `-Werror=tsan` across the entire codebase with
 *          zero compiler-specific warning-suppression flags in the Makefile.
 */
static inline void rbipc_thread_fence(memory_order mo) {
#if defined(__GNUC__) && !defined(__clang__) && RBIPC_TSAN_ENABLED
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wtsan"
    atomic_thread_fence(mo);
#pragma GCC diagnostic pop
#else
    atomic_thread_fence(mo);
#endif
}

/**
 * @def RBIPC_COUNTOF(arr)
 * @brief Layered compile-time array element count: ISO C2y `<stdcountof.h>`
 * `countof(arr)` (N3369) -> classic `sizeof(arr) / sizeof((arr)[0])`.
 */
#if RBIPC_CSTD_C2Y && defined(__has_include)
#if __has_include(<stdcountof.h>)
#include <stdcountof.h>
#define RBIPC_HAS_STDCOUNTOF 1
#endif
#endif
#if defined(RBIPC_HAS_STDCOUNTOF)
#define RBIPC_COUNTOF(arr) countof(arr)
#else
#define RBIPC_COUNTOF(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

#endif /* !__cplusplus */

#endif /* RBIPC_CSTD_H */
