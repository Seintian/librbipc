/**
 * @file rbipc_scope.h
 * @brief RAII-style lexical scope guards for paired acquire/release patterns.
 *
 * @details Uses a @c for-init + @c __attribute__((cleanup(...))) hybrid on
 *          GCC and Clang so scoped blocks (@c RBIPC_ERRNO_SCOPE() { ... },
 *          @c RBIPC_MPK_WRITE_SCOPE(ring) { ... }) behave like native control
 *          statements while guaranteeing cleanup execution on normal exit,
 *          @c return, @c break, @c continue, or @c goto. Falls back to pure
 *          ISO C99 @c for-loop exit semantics on non-GNU compilers.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_SCOPE_H
#define RBIPC_SCOPE_H

#include "rbipc_attr.h"

#include <errno.h>
#include <unistd.h>

#define RBIPC_SCOPE_CAT_IMPL(a, b) a##b
#define RBIPC_SCOPE_CAT(a, b) RBIPC_SCOPE_CAT_IMPL(a, b)

#if defined(__GNUC__) || defined(__clang__)
#define RBIPC_SCOPE_CLEANUP(fn) __attribute__((unused, cleanup(fn)))

/**
 * @brief Bind a typed cleanup guard to the following lexical C block.
 *
 * @details The outer @c for-loop owns the single-iteration control flag, while
 *          the inner @c for-loop declares the cleanup-attributed guard so that
 *          @c break, @c continue, @c return, and @c goto all execute
 *          @p cleanup_fn exactly once.
 */
#define RBIPC_SCOPE_GUARD(type, var, init_expr, cleanup_fn)                    \
    for (int RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__) = 1;                 \
         RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__);                         \
         RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__) = 0)                     \
        for (type var RBIPC_SCOPE_CLEANUP(cleanup_fn) = (init_expr);           \
             RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__);                     \
             RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__) = 0)
#else
#define RBIPC_SCOPE_CLEANUP(fn)

#define RBIPC_SCOPE_GUARD(type, var, init_expr, cleanup_fn)                    \
    for (int RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__) = 1;                 \
         RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__);                         \
         RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__) = 0)                     \
        for (type var = (init_expr);                                           \
             RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__); (cleanup_fn)(&var), \
                  RBIPC_SCOPE_CAT(rbipc_scope_once_, __LINE__) = 0)
#endif

/**
 * @brief Cleanup callback that restores a saved @c errno value.
 */
RBIPC_INLINE void rbipc_scope_restore_errno(const int *saved) {
    if (saved) {
        errno = *saved;
    }
}

/**
 * @brief Lexical block that saves @c errno on entry and restores it on exit.
 */
#define RBIPC_ERRNO_SCOPE()                                                    \
    RBIPC_SCOPE_GUARD (int, RBIPC_SCOPE_CAT(rbipc_saved_errno_, __LINE__),     \
                       errno, rbipc_scope_restore_errno)

/**
 * @brief Cleanup callback that closes an owned file descriptor if still >= 0.
 */
RBIPC_INLINE void rbipc_scope_close_fd(int *fd) {
    if (fd && *fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

/**
 * @brief Declare a scoped file descriptor that auto-closes unless disarmed
 *        by setting the variable to -1.
 */
#define RBIPC_FD_GUARD(var) int var RBIPC_SCOPE_CLEANUP(rbipc_scope_close_fd)

#endif /* RBIPC_SCOPE_H */
